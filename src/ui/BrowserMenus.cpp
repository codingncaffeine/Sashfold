#include "ui/BrowserImpl.h"

namespace sashfold::ui {

std::vector<Browser::Impl::Command> Browser::Impl::palette_command_list()
{
    std::vector<Command> commands;
    commands.push_back({ "New tab", [this] { new_tab(); } });
    commands.push_back({ "New private tab", [this] { new_private_tab(); } });
    for (Browser::Container const& container : containers)
        commands.push_back({ "New tab in " + container.shown(), [this, name = container.name] { new_tab_in(name); } });
    commands.push_back({ "Close tab", [this] { request_close(active); } });
    if (!closed_tabs.empty())
        commands.push_back({ "Reopen closed tab", [this] { reopen_closed_tab(); } });
    commands.push_back({ "Duplicate tab", [this] { duplicate_tab(active); } });
    commands.push_back({ "Reload", [this] { reload(); } });
    commands.push_back({ "Back", [this] { go(-1); } });
    commands.push_back({ "Forward", [this] { go(+1); } });
    commands.push_back({ "Find in page", [this] { open_find(); } });
    commands.push_back({ "More themes\xe2\x80\xa6", [this] { open_themes_page(); } });
    commands.push_back({ page_bookmarked() ? "Remove this page's bookmark" : "Bookmark this page", [this] { bookmark_page(); } });
    commands.push_back({ "Show or hide the bookmarks bar", [this] { toggle_bookmarks_bar(); } });
    commands.push_back({ "Manage bookmarks", [this] { open_bookmarks_page(); } });
    commands.push_back({ "Reader mode", [this] { toggle_reader(); } });
    commands.push_back({ "Developer tools", [this] { toggle_devtools(); } });
    commands.push_back({ "View source", [this] { view_source(); } });
    commands.push_back({ "Settings", [this] { open_settings(); } });
    commands.push_back({ "Go to the home page", [this] { go_home(); } });
    for (std::size_t i = 0; i < tabs.size(); ++i)
        commands.push_back({ "Switch to tab: " + tab_title(tabs[i]), [this, i] { select_tab(i); } });
    for (Browser::ThemePreset const& preset : theme_presets)
        commands.push_back({ "Theme: " + preset.name, [this, path = preset.path] { put_on_theme(path); } });
    return commands;
}

void Browser::Impl::filter_palette()
{
    std::vector<std::string> words;
    std::string const query = ascii_lowercase(palette_query);
    std::size_t start = 0;
    while (start < query.size()) {
        while (start < query.size() && query[start] == ' ')
            ++start;
        std::size_t end = start;
        while (end < query.size() && query[end] != ' ')
            ++end;
        if (end > start)
            words.push_back(query.substr(start, end - start));
        start = end;
    }
    palette_matches.clear();
    for (std::size_t i = 0; i < palette_commands.size(); ++i) {
        std::string const label = ascii_lowercase(palette_commands[i].label);
        bool all = true;
        for (std::string const& word : words)
            all = all && label.find(word) != std::string::npos;
        if (all)
            palette_matches.push_back(i);
    }
    palette_index = 0;
    dirty.mark();
}

void Browser::Impl::open_palette(std::string const& query)
{
    blur_address();
    blur_find();
    hints_active = false;
    palette_open = true;
    palette_query = query;
    palette_caret = query.size();
    palette_select_all = false;
    palette_commands = palette_command_list();
    filter_palette();
    refresh_hover();
}

void Browser::Impl::close_palette()
{
    if (!palette_open)
        return;
    palette_open = false;
    palette_query.clear();
    palette_caret = 0;
    palette_select_all = false;
    palette_commands.clear();
    palette_matches.clear();
    palette_index = 0;
    refresh_hover();
    dirty.mark();
}

std::string Browser::Impl::palette_selection() const
{
    if (!palette_open || palette_index >= palette_matches.size())
        return {};
    return palette_commands[palette_matches[palette_index]].label;
}

void Browser::Impl::run_palette_match(std::size_t which)
{
    if (which >= palette_matches.size()) {
        close_palette();
        return;
    }
    std::function<void()> const run = palette_commands[palette_matches[which]].run;
    close_palette();
    if (run)
        run();
    dirty.mark();
}

void Browser::Impl::edit_palette(KeyEvent const& key)
{
    if (key.key == Key::Enter) {
        run_palette_match(palette_index);
        return;
    }
    if (key.key == Key::Escape) {
        close_palette();
        return;
    }
    if (key.key == Key::Down || key.key == Key::Up) {
        if (!palette_matches.empty()) {
            std::size_t const count = palette_matches.size();
            palette_index = key.key == Key::Down ? (palette_index + 1) % count : (palette_index + count - 1) % count;
            dirty.mark();
        }
        return;
    }
    if (edit_text(palette_query, palette_caret, palette_select_all, key))
        filter_palette();
}

void Browser::Impl::type_into_palette(char32_t code_point)
{
    if (palette_select_all) {
        palette_query.clear();
        palette_caret = 0;
        palette_select_all = false;
    }
    std::string utf8;
    append_utf8(utf8, code_point);
    palette_query.insert(palette_caret, utf8);
    palette_caret += utf8.size();
    filter_palette();
}

void Browser::Impl::put_on_theme(std::string const& path)
{
    std::vector<std::string> problems;
    std::optional<Theme> loaded = Theme::load(path, &problems);
    if (!loaded)
        return;
    set_base_theme(std::move(*loaded));
    theme_request = path;
    theme_file_now = path;
    if (!engine_self) {
        // Kept: by its file, or by none for the one a build ships.
        Settings changed = settings();
        changed.theme = path == shipped_theme_file ? std::string() : path;
        if (settings_store->set(changed))
            settings_taken = settings_store->changes();
    }
    // A page put it on — its own page of themes, a theme it downloaded:
    // the theme is the window's, and the shell that keeps the chrome
    // puts it on there and on every other page.
    if (engine_self)
        ask_shell([path](Impl& shell, std::size_t tab) { shell.put_on_theme_from(path, tab); });
}

void Browser::Impl::put_on_theme_from(std::string const& path, std::size_t from)
{
    std::shared_ptr<Engine> const asker = from < tabs.size() ? tabs[from].engine : nullptr;
    theme_told_by = asker.get();
    put_on_theme(path);
    theme_told_by = nullptr;
}

void Browser::Impl::tidy_menu(std::vector<MenuItem>& items)
{
    std::vector<MenuItem> kept;
    for (MenuItem& item : items) {
        if (item.separator() && (kept.empty() || kept.back().separator()))
            continue;
        tidy_menu(item.children);
        kept.push_back(std::move(item));
    }
    while (!kept.empty() && kept.back().separator())
        kept.pop_back();
    items = std::move(kept);
}

void Browser::Impl::open_menu(std::vector<MenuItem> items, int x, int y, bool right_aligned)
{
    close_menus();
    close_downloads_panel();
    tidy_menu(items);
    if (items.empty())
        return;
    MenuLevel level;
    level.items = std::move(items);
    level.x = x;
    level.y = y;
    level.right_aligned = right_aligned;
    menus.push_back(std::move(level));
    refresh_hover();
    dirty.mark();
}

void Browser::Impl::close_menus()
{
    close_picker();
    if (menus.empty())
        return;
    menus.clear();
    select_list = nullptr;
    main_menu_open = false;
    site_menu_open = false;
    refresh_hover();
    dirty.mark();
}

std::size_t Browser::Impl::last_first_row(MenuLevel const& level, MenuBox const& box) const
{
    int room = box.box.height - 2 * menu_inset();
    std::size_t first = level.items.size();
    while (first > 0) {
        room -= level.items[first - 1].separator() ? menu_separator_height() : menu_row_height();
        if (room < 0)
            break;
        --first;
    }
    return std::min(first, level.items.empty() ? 0 : level.items.size() - 1);
}

bool Browser::Impl::scroll_menu(std::size_t at, int rows)
{
    ChromeLayout const c = layout_chrome();
    if (at >= menus.size() || at >= c.menus.size())
        return false;
    MenuLevel& level = menus[at];
    auto const last = static_cast<std::ptrdiff_t>(last_first_row(level, c.menus[at]));
    auto const next = static_cast<std::size_t>(std::clamp(static_cast<std::ptrdiff_t>(level.first_row) + rows, std::ptrdiff_t { 0 }, last));
    if (next == level.first_row)
        return false;
    level.first_row = next;
    menus.resize(at + 1); // a submenu hung beside a row that has moved
    refresh_hover();
    dirty.mark();
    return true;
}

void Browser::Impl::show_highlighted_row()
{
    ChromeLayout const c = layout_chrome();
    if (menus.empty() || c.menus.size() != menus.size() || !menus.back().highlighted)
        return;
    MenuLevel& level = menus.back();
    std::size_t const row = *level.highlighted;
    if (row < level.first_row) {
        level.first_row = row;
        // (With the label of its group, when that is just above.)
        if (row > 0 && level.items[row - 1].heading)
            --level.first_row;
        return;
    }
    int room = c.menus.back().box.height - 2 * menu_inset();
    std::size_t first = row + 1;
    while (first > 0) {
        room -= level.items[first - 1].separator() ? menu_separator_height() : menu_row_height();
        if (room < 0)
            break;
        --first;
    }
    level.first_row = std::clamp(level.first_row, std::min(first, row), row);
}

std::optional<std::size_t> Browser::Impl::next_choosable(std::vector<MenuItem> const& items,
    std::optional<std::size_t> from, bool forwards)
{
    std::size_t const count = items.size();
    if (count == 0)
        return std::nullopt;
    std::size_t index = from ? *from : (forwards ? count - 1 : 0);
    for (std::size_t step = 0; step < count; ++step) {
        index = forwards ? (index + 1) % count : (index + count - 1) % count;
        if (items[index].choosable())
            return index;
    }
    return std::nullopt;
}

void Browser::Impl::open_submenu(std::size_t level, std::size_t index, bool highlight_first)
{
    if (level >= menus.size() || index >= menus[level].items.size())
        return;
    menus.resize(level + 1);
    MenuLevel next;
    next.items = menus[level].items[index].children;
    next.parent_row = index;
    next.bookmark_folder = menus[level].items[index].bookmark;
    if (highlight_first)
        next.highlighted = next_choosable(next.items, std::nullopt, true);
    menus[level].highlighted = index;
    menus.push_back(std::move(next));
    dirty.mark();
}

void Browser::Impl::choose_menu_item_at(std::size_t level, std::size_t index, bool by_keyboard)
{
    if (level >= menus.size() || index >= menus[level].items.size())
        return;
    MenuItem& item = menus[level].items[index];
    if (!item.choosable())
        return;
    if (!item.children.empty()) {
        open_submenu(level, index, by_keyboard);
        return;
    }
    std::function<void()> const run = std::move(item.run);
    close_menus();
    if (run)
        run();
    refresh_hover();
    dirty.mark();
}

bool Browser::Impl::choose_menu_item(std::string const& label)
{
    for (std::size_t level = menus.size(); level-- > 0;) {
        std::vector<MenuItem> const& items = menus[level].items;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (items[i].label == label && items[i].choosable()) {
                choose_menu_item_at(level, i, false);
                return true;
            }
        }
    }
    return false;
}

std::string Browser::Impl::menu_text() const
{
    std::string out;
    if (menus.empty())
        return out;
    for (MenuItem const& item : menus.back().items) {
        if (!out.empty())
            out += " | ";
        if (item.separator()) {
            out += "-";
            continue;
        }
        std::string const label = (item.checked ? "*" : "") + item.label + (item.children.empty() ? "" : " >");
        out += item.enabled ? label : "(" + label + ")";
    }
    return out;
}

void Browser::Impl::follow_pointer_in_menus(int from_x, int from_y)
{
    if (hover != Hover::MenuRow || hover_level >= menus.size())
        return;
    std::size_t const level = hover_level;
    std::size_t const index = hover_index;
    bool const submenu_open = menus.size() > level + 1;
    if (menus[level].highlighted == index && (submenu_open || menus[level].items[index].children.empty()))
        return;
    if (submenu_open && from_x >= 0) {
        ChromeLayout const c = layout_chrome();
        if (level + 1 < c.menus.size()) {
            int const dx = mouse_x - from_x;
            int const dy = std::abs(mouse_y - from_y);
            bool const towards = c.menus[level + 1].box.x >= c.menus[level].box.x ? dx > 0 : dx < 0;
            if (towards && dy <= 2 * std::abs(dx))
                return;
        }
    }
    menus.resize(level + 1);
    menus[level].highlighted = index;
    if (!menus[level].items[index].children.empty())
        open_submenu(level, index, false);
    dirty.mark();
}

void Browser::Impl::menu_key(KeyEvent const& key)
{
    std::size_t const last = menus.size() - 1;
    std::optional<std::size_t> const highlighted = menus[last].highlighted;
    if (select_list) {
        select_list_key(key);
        return;
    }
    switch (key.key) {
    case Key::Escape:
        if (last > 0)
            menus.pop_back();
        else
            close_menus();
        break;
    case Key::Menu:
    case Key::F10:
        close_menus();
        break;
    case Key::Down: menus[last].highlighted = next_choosable(menus[last].items, highlighted, true); break;
    case Key::Up: menus[last].highlighted = next_choosable(menus[last].items, highlighted, false); break;
    case Key::Home: menus[last].highlighted = next_choosable(menus[last].items, std::nullopt, true); break;
    case Key::End: menus[last].highlighted = next_choosable(menus[last].items, std::nullopt, false); break;
    case Key::Right:
        if (highlighted && menus[last].items[*highlighted].choosable()
            && !menus[last].items[*highlighted].children.empty())
            open_submenu(last, *highlighted, true);
        break;
    case Key::Left:
        if (last > 0)
            menus.pop_back();
        break;
    case Key::Enter: // not Space: its text would arrive after the menu closed, at whatever has the focus
        if (highlighted)
            choose_menu_item_at(last, *highlighted, true);
        break;
    default:
        break;
    }
    show_highlighted_row();
    dirty.mark();
}

void Browser::Impl::menu_letter(char32_t code_point)
{
    if (select_list) {
        std::vector<std::string> labels;
        for (MenuItem const& item : menus.back().items)
            labels.push_back(item.choosable() ? item.label : std::string());
        if (std::optional<std::size_t> const found = find_as_typed(code_point, labels, menus.back().highlighted)) {
            menus.back().highlighted = found;
            show_highlighted_row();
            dirty.mark();
        } else if (code_point == U' ' && typed_ahead.empty() && menus.back().highlighted) {
            choose_menu_item_at(menus.size() - 1, *menus.back().highlighted, true);
        }
        return;
    }
    MenuLevel& level = menus.back();
    std::size_t const count = level.items.size();
    if (count == 0 || code_point >= 0x80)
        return;
    auto const lower = [](char32_t c) {
        return static_cast<char32_t>(to_ascii_lowercase(static_cast<unsigned char>(c)));
    };
    std::size_t index = level.highlighted.value_or(count - 1);
    for (std::size_t step = 0; step < count; ++step) {
        index = (index + 1) % count;
        MenuItem const& item = level.items[index];
        if (!item.choosable() || static_cast<unsigned char>(item.label[0]) >= 0x80)
            continue;
        if (lower(static_cast<unsigned char>(item.label[0])) == lower(code_point)) {
            level.highlighted = index;
            show_highlighted_row();
            dirty.mark();
            return;
        }
    }
}

Browser::Impl::MenuItem Browser::Impl::menu_item(std::string label, std::string shortcut, std::function<void()> run, bool enabled)
{
    MenuItem item;
    item.label = std::move(label);
    item.shortcut = std::move(shortcut);
    item.run = std::move(run);
    item.enabled = enabled;
    return item;
}

bool Browser::Impl::can_view_source() const
{
    Tab const* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    return entry && !entry->internal;
}

void Browser::Impl::view_source()
{
    Tab const* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    if (!entry || entry->internal)
        return;
    if (std::optional<net::Url> const url = net::parse_url("view-source:" + entry->final_url.serialize()))
        queue(active, *url, Mode::Push);
}

std::vector<Browser::Impl::MenuItem> Browser::Impl::container_items(std::function<void(std::string const&)> const& open_in) const
{
    std::vector<MenuItem> items;
    items.push_back(menu_item("No container", {}, [open_in] { open_in({}); }));
    for (Browser::Container const& container : containers)
        items.push_back(menu_item(container.shown(), {}, [open_in, name = container.name] { open_in(name); }));
    return items;
}

dom::Element const* Browser::Impl::hit_picture(layout::Fragment const& fragment, float x, float y)
{
    if (!reachable_within(fragment, x, y))
        return nullptr;
    for (layout::Fragment const& child : fragment.children) {
        if (dom::Element const* const hit = hit_picture(child, x, y))
            return hit;
    }
    if (fragment.image && fragment.element && x >= fragment.x && x < fragment.x + fragment.width
        && y >= fragment.y && y < fragment.y + fragment.height)
        return fragment.element;
    return nullptr;
}

std::optional<net::Url> Browser::Impl::picture_under(int x, int y)
{
    Tab* const tab = active_tab();
    HistoryEntry const* const entry = tab ? tab->current() : nullptr;
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    if (!tab || !entry || !point)
        return std::nullopt;
    std::vector<FrameStep> const chain = frames_at(*tab, point->first, point->second);
    layout::Fragment const* root = &tab->layout.root;
    net::Url base = base_of(*tab, *entry);
    float px = point->first;
    float py = point->second;
    if (!chain.empty()) {
        root = &chain.back().view->layout.root;
        base = chain.back().view->realm->base_url();
        px = chain.back().x;
        py = chain.back().y;
    }
    dom::Element const* const hit = hit_picture(*root, px, py);
    if (!hit || !hit->is_html("img"))
        return std::nullopt;
    std::optional<ImageSource> const source = select_image_source(*hit, &base, tab->style_media);
    return source ? std::optional<net::Url>(source->url) : std::nullopt;
}

std::string Browser::Impl::picture_extension(std::vector<std::uint8_t> const& bytes)
{
    auto const begins = [&](std::string_view prefix) {
        return bytes.size() >= prefix.size()
            && std::equal(prefix.begin(), prefix.end(), bytes.begin(),
                [](char a, std::uint8_t b) { return static_cast<std::uint8_t>(a) == b; });
    };
    if (begins("\x89PNG"))
        return ".png";
    if (begins("GIF8"))
        return ".gif";
    if (begins("\xFF\xD8"))
        return ".jpg";
    if (begins("BM"))
        return ".bmp";
    if (begins("<svg") || begins("<?xml"))
        return ".svg";
    return {};
}

void Browser::Impl::save_picture(net::Url const& url)
{
    Tab* const tab = active_tab();
    if (!tab || downloads_directory.empty())
        return;
    HistoryEntry const* const entry = tab->current();
    std::optional<std::vector<std::uint8_t>> const bytes = image_fetcher(*tab)(url);
    if (!bytes) {
        tab->status = "Could not fetch " + url.serialize();
    } else {
        std::string const referrer = entry ? referrer_for(&entry->final_url, url) : std::string();
        // A name without an extension — a data: URL's, a script's
        // endpoint — takes the one its bytes say it should have.
        std::string name = download_file_name(nullptr, url);
        if (name.find('.') == std::string::npos)
            name += picture_extension(*bytes);
        DownloadResult const saved = save_download(downloads_directory, name, *bytes, url, referrer);
        note_download(saved, name, url.serialize(), {}, bytes->size());
        tab->status = saved.error.empty() ? "Saved " + saved.file_name + " to " + downloads_directory
                                          : "Could not save the picture: " + saved.error;
    }
    dirty.mark();
}

bool Browser::Impl::page_allows_menu(Tab& tab, int x, int y)
{
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    if (!point || !tab.document)
        return true;
    std::vector<FrameStep> const chain = frames_at(tab, point->first, point->second);
    FrameView* const view = chain.empty() ? nullptr : chain.back().view;
    bindings::Realm* const realm = view ? view->realm : tab.realm.get();
    if (!realm)
        return true;
    layout::Fragment const& root = view ? view->layout.root : tab.layout.root;
    float const px = view ? chain.back().x : point->first;
    float const py = view ? chain.back().y : point->second;
    dom::Element const* const target = target_at(root, px, py, view ? view->styles : tab.styles);
    if (!target)
        return true;
    ChromeLayout const chrome = layout_chrome();
    bindings::MouseInit init;
    init.button = 2;
    init.client_x = static_cast<int>(std::lround(to_css_px(tab, view ? px : static_cast<float>(x - chrome.content.x))));
    init.client_y = static_cast<int>(std::lround(to_css_px(tab, 
        view ? py - static_cast<float>(view->scroll_y) : static_cast<float>(y - chrome.content.y))));
    dom::Element& element = const_cast<dom::Element&>(*target);
    script_started = std::chrono::steady_clock::now();
    realm->dispatch_mouse_event(element, "mousedown", init);
    bool const proceed = realm->dispatch_mouse_event(element, "contextmenu", init);
    ensure_fresh(tab);
    dirty.mark();
    return proceed;
}

void Browser::Impl::open_content_menu(int x, int y, bool regardless)
{
    Tab* const tab = active_tab();
    if (!tab)
        return;
    blur_address();
    blur_find();
    if (pages_in_engines) {
        auto const [px, py] = to_page(x, y);
        ask(*tab, [px, py, regardless](Browser& shell) { shell.m_impl->open_content_menu(px, py, regardless); });
        return;
    }
    bool const allowed = page_allows_menu(*tab, x, y);
    if (!tab->document || (!allowed && !regardless))
        return;
    update_hover(x, y); // the page may have changed under the pointer
    std::vector<MenuItem> items;
    bool specific = false;
    if (hover_link) {
        net::Url const url = *hover_link;
        bool const opens = is_navigable_scheme(url.scheme);
        SentBy const by = sender_of(*tab);
        items.push_back(menu_item("Open link in new tab", {}, [this, url, by] { open_in_new_tab(url, by); }, opens));
        if (!containers.empty()) {
            MenuItem in_container = menu_item("Open link in new container tab", {}, {}, opens);
            in_container.children = container_items(
                [this, url, by](std::string const& name) { open_tab_beside(name, url, active, false, nullptr, std::nullopt, by); });
            items.push_back(std::move(in_container));
        }
        items.push_back(menu_item("Open link in new private tab", {}, [this, url] { open_link_privately(url); }, opens));
        items.push_back({});
        items.push_back(menu_item("Copy link address", {}, [this, url] { write_clipboard(url.serialize()); }));
        items.push_back(menu_item("Download link", {}, [this, url] { download_link(url); },
            (url.scheme == "http" || url.scheme == "https" || url.scheme == "file" || url.scheme == "data") && !downloads_directory.empty()));
        specific = true;
    }
    if (std::optional<net::Url> const picture = picture_under(x, y)) {
        net::Url const url = *picture;
        items.push_back({});
        items.push_back(menu_item("Open image in new tab", {}, [this, url, by = sender_of(*tab)] { open_in_new_tab(url, by); }));
        items.push_back(menu_item("Copy image address", {}, [this, url] { write_clipboard(url.serialize()); }));
        items.push_back(menu_item("Save image", {}, [this, url] { save_picture(url); }, !downloads_directory.empty()));
        specific = true;
    }
    dom::Element const* const control = control_at(x, y);
    bool const field = control && layout::is_text_kind(layout::control_kind(*control))
        && !control->has_attribute("disabled");
    if (field) {
        // A right click in a field it does not have the focus puts the
        // caret there, as a left one does; in the focused one the
        // selection stays: the menu is about it.
        if (tab->controls.focused != control)
            press_in_text_control(*tab, x, y, false);
        field_drag.reset();
        // A misspelled word under the pointer: the dictionary's spellings of
        // it first, then "Add to dictionary", as every engine offers them.
        if (spell && spell->ready() && !control->has_attribute("readonly")) {
            std::optional<std::size_t> const at = field_index_at(*tab, *control, x, y);
            layout::ControlState const& state = state_of(*tab, *control);
            for (auto const& [start, end] : state.misspelled) {
                if (!at || *at < start || *at > end)
                    continue;
                std::u32string const word = field_text(*tab, *control).substr(start, end - start);
                std::vector<std::u32string> const spellings = spell->suggest(word);
                for (std::u32string const& spelling : spellings) {
                    std::size_t const from = start;
                    std::size_t const to = end;
                    items.push_back(menu_item(utf8_of(spelling), {}, [this, from, to, spelling] {
                        if (Tab* const with_control = tab_with_focused_control())
                            field_edit(*with_control, *with_control->controls.focused, "insertReplacementText", from, to, spelling);
                    }));
                }
                if (spellings.empty())
                    items.push_back(menu_item("No spelling suggestions", {}, [] {}, false));
                items.push_back(menu_item("Add to dictionary", {}, [this, word] {
                    spell->add_word(word);
                    for (Tab& each : tabs) {
                        if (each.document && each.controls.focused)
                            spell_check_control(each, *each.controls.focused);
                    }
                }));
                items.push_back({});
                break;
            }
        }
        bool const locked = control->has_attribute("readonly");
        bool const can_paste = clipboard_has_something() && !locked;
        // What there is to cut or copy is the selected text (a
        // password's never).
        std::optional<std::string> const chosen = selected_in_control(*tab);
        bool const can_copy = chosen && !chosen->empty();
        bool const has_value = !layout::control_value(*control, &tab->controls).empty();
        items.push_back({});
        items.push_back(menu_item("Cut", "Ctrl+X", [this] { cut_in_control(); }, can_copy && !locked));
        items.push_back(menu_item("Copy", "Ctrl+C", [this] { copy_selection(); }, can_copy));
        items.push_back(menu_item("Paste", "Ctrl+V", [this] { paste(); }, can_paste));
        items.push_back({});
        items.push_back(menu_item("Select all", "Ctrl+A", [this] {
            if (Tab* const with_control = tab_with_focused_control())
                select_all_in_control(*with_control);
        }, has_value));
        if (spell_checked(*control))
            add_spelling_rows(items);
        specific = true;
    } else if (std::optional<EditingFocus> const editing = editing_focus(*tab)) {
        // A misspelled word under the pointer: its spellings, then "Add to
        // dictionary", as in a field.
        refresh_editor_spelling(*tab);
        if (std::optional<EditingSurface> const surface = spell ? surface_of(*tab, editing->frame) : std::nullopt) {
            ChromeLayout const c = layout_chrome();
            float const px = static_cast<float>(x - c.content.x) - surface->x;
            float const py = static_cast<float>(y - c.content.y + tab->scroll_y) - surface->y;
            std::optional<TextPosition> const at = position_at(*surface->runs, px, py);
            std::optional<std::pair<dom::Node*, std::uint32_t>> const point = at ? dom_point_of(*surface->runs, *at) : std::nullopt;
            for (Tab::EditorMisspelling const& wrong : tab->editor_misspelled) {
                if (!point || point->first != wrong.node || point->second < wrong.from || point->second > wrong.to)
                    continue;
                std::u32string const word = wrong.word;
                std::vector<std::u32string> const spellings = spell->suggest(word);
                for (std::u32string const& spelling : spellings) {
                    items.push_back(menu_item(utf8_of(spelling), {}, [this, node = wrong.node, from = wrong.from, to = wrong.to, spelling] {
                        Tab* const front = active_tab();
                        std::optional<EditingFocus> const now = front ? editing_focus(*front) : std::nullopt;
                        if (!now)
                            return;
                        // Still a misspelling of the editor as it is now
                        // (and so a node still in it).
                        refresh_editor_spelling(*front);
                        bool const still = std::any_of(front->editor_misspelled.begin(), front->editor_misspelled.end(),
                            [&](Tab::EditorMisspelling const& m) { return m.node == node && m.from == from && m.to == to; });
                        if (!still)
                            return;
                        script_started = std::chrono::steady_clock::now();
                        dom::Node& text = const_cast<dom::Node&>(*node);
                        now->realm->set_selection(text, from, text, to);
                        now->realm->edit("insertReplacementText", utf8_of(spelling));
                        edited(*front);
                    }));
                }
                if (spellings.empty())
                    items.push_back(menu_item("No spelling suggestions", {}, [] {}, false));
                items.push_back(menu_item("Add to dictionary", {}, [this, word] {
                    spell->add_word(word);
                    for (Tab& each : tabs) {
                        each.editor_spelled_host = nullptr; // checked again at the next look
                        if (each.document && each.controls.focused)
                            spell_check_control(each, *each.controls.focused);
                    }
                    dirty.mark();
                }));
                items.push_back({});
                break;
            }
        }
        // A rich editor's menu: what its keys do, as every browser offers.
        bool const has_selection = !selected_text(*tab).empty();
        bool const can_paste = clipboard_has_something();
        auto const chord = [this](char32_t letter, bool shift) {
            KeyEvent key;
            key.key = Key::Letter;
            key.letter = letter;
            key.ctrl = true;
            key.shift = shift;
            if (Tab* const active_one = active_tab())
                editing_key(*active_one, key);
        };
        items.push_back({});
        items.push_back(menu_item("Cut", "Ctrl+X", [chord] { chord(U'X', false); }, has_selection));
        items.push_back(menu_item("Copy", "Ctrl+C", [this] { copy_selection(); }, has_selection));
        items.push_back(menu_item("Paste", "Ctrl+V", [chord] { chord(U'V', false); }, can_paste));
        items.push_back(menu_item("Paste as plain text", "Ctrl+Shift+V", [chord] { chord(U'V', true); }, can_paste));
        items.push_back({});
        items.push_back(menu_item("Select all", "Ctrl+A", [chord] { chord(U'A', false); }));
        if (editor_spell_checked(*editing->host))
            add_spelling_rows(items);
        specific = true;
    } else if (!selected_text(*tab).empty()) {
        items.push_back({});
        items.push_back(menu_item("Copy", "Ctrl+C", [this] { copy_selection(); }));
        specific = true;
    }
    if (!specific) {
        items.push_back(menu_item("Back", "Alt+Left", [this] { go(-1); }, can_go(-1)));
        items.push_back(menu_item("Forward", "Alt+Right", [this] { go(+1); }, can_go(+1)));
        items.push_back(menu_item("Reload", "Ctrl+R", [this] { reload(); }));
        items.push_back({});
        items.push_back(menu_item("Select all", "Ctrl+A", [this] {
            if (Tab* const current = active_tab())
                select_all_text(*current);
        }, !tab->runs.empty()));
        items.push_back({});
        items.push_back(menu_item("View page source", "Ctrl+U", [this] { view_source(); }, can_view_source()));
    }
    // What extensions add for what is here.
    {
        ext::MenuPlace place;
        place.page = tab->content_url;
        place.link = hover_link;
        place.picture = picture_under(x, y);
        place.selection = selected_text(*tab);
        place.editable = field;
        add_extension_rows(items, *tab, place);
    }
    // The point the reader asked about, as the page's own coordinates:
    // the panel opening moves the content's bottom edge, never its top.
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    items.push_back({});
    items.push_back(menu_item("Inspect", "F12", [this, point] {
        if (!devtools_open)
            toggle_devtools();
        Tab* const current = active_tab();
        if (current && point)
            inspect_page_point(*current, point->first, point->second);
    }, point.has_value()));
    open_menu(std::move(items), x + 1, y + 1);
}

void Browser::Impl::reload_tab(std::size_t index)
{
    if (index >= tabs.size())
        return;
    Tab& tab = tabs[index];
    HistoryEntry const* const entry = tab.current();
    if (!entry)
        return;
    if (pages_in_engines) {
        // Which page is there now the page's engine knows, and not the shell,
        // which hears of a new one a moment later: an extension told by a page
        // that it has loaded would have the one before it loaded again.
        leave_script(tab);
        std::uint64_t const sent = ++tab.loads_sent;
        if (tab.load_address.empty())
            tab.load_address = entry->url.serialize();
        ask(tab, [sent](Browser& shell) {
            shell.m_impl->script_left();
            shell.m_impl->tabs.front().loads_heard = sent;
            shell.m_impl->reload_tab(0);
        });
        dirty.mark();
        return;
    }
    // (Its first page still on its way is as new as it would be.)
    bool const coming = tab.navigating || std::any_of(pending.begin(), pending.end(), [index](Pending const& load) { return load.tab == index; });
    if (!(coming && tab.history.size() == 1 && is_about_blank(entry->url)))
        queue(index, entry->url, Mode::Reload, false, std::nullopt, false, SentBy { entry->sent_by, entry->sent_by_opaque });
}

void Browser::Impl::close_other_tabs(std::size_t keep)
{
    if (keep >= tabs.size())
        return;
    // A pinned tab is not one of "the others": it closes when it is
    // asked to itself, and not in passing.
    for (std::size_t i = tabs.size(); i-- > 0;) {
        if (i != keep && !tabs[i].pinned)
            request_close(i);
    }
}

void Browser::Impl::close_tabs_after(std::size_t index)
{
    for (std::size_t i = tabs.size(); i-- > index + 1;) {
        if (!tabs[i].pinned)
            request_close(i);
    }
}

bool Browser::Impl::closable_besides(std::size_t index, bool after_only) const
{
    for (std::size_t i = after_only ? index + 1 : 0; i < tabs.size(); ++i) {
        if (i != index && !tabs[i].pinned)
            return true;
    }
    return false;
}

void Browser::Impl::open_tab_menu(std::size_t index, int x, int y)
{
    if (index >= tabs.size())
        return;
    std::vector<MenuItem> items;
    items.push_back(menu_item("New tab", "Ctrl+T", [this] { new_tab(); }));
    items.push_back({});
    items.push_back(menu_item("Reload tab", "Ctrl+R", [this, index] { reload_tab(index); }));
    items.push_back(menu_item("Duplicate tab", {}, [this, index] { duplicate_tab(index); }));
    bool const pinned = tabs[index].pinned;
    items.push_back(menu_item(pinned ? "Unpin tab" : "Pin tab", {}, [this, index, pinned] { set_pinned(index, !pinned); }));
    items.push_back({});
    items.push_back(menu_item("Close tab", "Ctrl+W", [this, index] { request_close(index); }));
    items.push_back(menu_item("Close other tabs", {}, [this, index] { close_other_tabs(index); },
        closable_besides(index, false)));
    items.push_back(menu_item("Close tabs to the right", {}, [this, index] { close_tabs_after(index); },
        closable_besides(index, true)));
    items.push_back({});
    items.push_back(menu_item("Reopen closed tab", "Ctrl+Shift+T", [this] { reopen_closed_tab(); },
        !closed_tabs.empty()));
    open_menu(std::move(items), x + 1, y + 1);
}

void Browser::Impl::cut_address()
{
    if (address.empty())
        return;
    // What is selected; with nothing selected, all of it.
    if (!address_selected())
        address_select_all();
    auto const [from, to] = address_range();
    platform::write_clipboard_text(address.substr(from, to - from));
    address_replace(from, to, {});
    suggest(false);
    dirty.mark();
}

void Browser::Impl::open_address_menu(int x, int y)
{
    blur_find();
    focus_address(true);
    std::optional<std::string> const clipboard = platform::read_clipboard_text();
    bool const can_paste = clipboard && !clipboard->empty();
    bool const has_text = !address.empty();
    std::vector<MenuItem> items;
    items.push_back(menu_item("Cut", "Ctrl+X", [this] { cut_address(); }, has_text));
    items.push_back(menu_item("Copy", "Ctrl+C", [this] { copy_selection(); }, has_text));
    items.push_back(menu_item("Paste", "Ctrl+V", [this] { paste(); }, can_paste));
    items.push_back(menu_item("Paste and go", {}, [this] {
        std::optional<std::string> const text = platform::read_clipboard_text();
        if (!text || trim(*text).empty())
            return;
        blur_address();
        navigate(*text);
    }, can_paste));
    items.push_back({});
    items.push_back(menu_item("Select all", "Ctrl+A", [this] { focus_address(true); }, has_text));
    open_menu(std::move(items), x + 1, y + 1);
}

void Browser::Impl::open_main_menu()
{
    ChromeLayout const c = layout_chrome();
    std::vector<MenuItem> items;
    // A newer release, when the daily check was told of one: first, and
    // set off from the rest. It opens the release's page; nothing is
    // downloaded.
    if (!newer_version.empty()) {
        items.push_back(menu_item("Sashfold " + newer_version + (update_waits ? " installs at the next start" : " is out"), {}, [this] {
            if (std::optional<net::Url> const page = net::parse_url(release_page_address(newer_version)))
                open_in_new_tab(*page);
        }));
        items.push_back(MenuItem {});
    }
    items.push_back(menu_item("New tab", "Ctrl+T", [this] { new_tab(); }));
    items.push_back(menu_item("New private tab", "Ctrl+Shift+N", [this] { new_private_tab(); }));
    if (!containers.empty()) {
        MenuItem in_container = menu_item("New container tab", {}, {});
        in_container.children = container_items([this](std::string const& name) { new_tab_in(name); });
        items.push_back(std::move(in_container));
    }
    items.push_back({});
    items.push_back(menu_item("Find in page", "Ctrl+F", [this] { open_find(); }));
    MenuItem reader = menu_item("Reader mode", {}, [this] { toggle_reader(); }, reader_available());
    if (Tab const* const tab = active_tab(); tab && tab->current())
        reader.checked = tab->current()->url.scheme == "reader";
    items.push_back(std::move(reader));
    {
        MenuItem marks = menu_item("Bookmarks", {}, {});
        marks.children.push_back(menu_item(page_bookmarked() ? "Remove this page's bookmark" : "Bookmark this page", "Ctrl+D",
            [this] { bookmark_page(); }, can_bookmark_page()));
        MenuItem shown = menu_item("Show the bookmarks bar", "Ctrl+Shift+B", [this] { toggle_bookmarks_bar(); });
        shown.checked = bookmarks.bar_mode() != BookmarksBarMode::Never;
        marks.children.push_back(std::move(shown));
        marks.children.push_back(menu_item("Manage bookmarks", "Ctrl+Shift+O", [this] { open_bookmarks_page(); }));
        if (!bookmarks.bar().children.empty()) {
            marks.children.push_back({});
            for (MenuItem& item : bookmark_menu_items(bookmarks.bar().children, 0))
                marks.children.push_back(std::move(item));
        }
        if (!bookmarks.other().children.empty()) {
            marks.children.push_back({});
            for (MenuItem& item : bookmark_menu_items(bookmarks.other().children, 0))
                marks.children.push_back(std::move(item));
        }
        items.push_back(std::move(marks));
    }
    {
        // History: the page about it, clearing, the tabs closed last —
        // each comes back where it stood — and the pages visited last.
        MenuItem past = menu_item("History", {}, {});
        past.children.push_back(menu_item("Show all history", "Ctrl+H", [this] { open_own_page("about:history"); }));
        past.children.push_back(
            menu_item("Clear browsing data\xe2\x80\xa6", "Ctrl+Shift+Del", [this] { open_own_page("about:history?view=clear"); }));
        past.children.push_back({});
        past.children.push_back(menu_item("Reopen closed tab", "Ctrl+Shift+T", [this] { reopen_closed_tab(); }, !closed_tabs.empty()));
        std::vector<HistoryVisit> const latest = history_store->visits({}, 60);
        std::vector<std::string> shown;
        for (HistoryVisit const& visit : latest) {
            if (shown.size() >= 10)
                break;
            if (std::find(shown.begin(), shown.end(), visit.url) != shown.end())
                continue;
            if (shown.empty())
                past.children.push_back({});
            shown.push_back(visit.url);
            std::string label = visit.title.empty() ? visit.url : visit.title;
            if (label.size() > 60) {
                std::size_t cut = 57;
                while (cut > 0 && (static_cast<unsigned char>(label[cut]) & 0xC0) == 0x80)
                    --cut; // not inside a character
                label = label.substr(0, cut) + "\xe2\x80\xa6";
            }
            past.children.push_back(menu_item(std::move(label), {}, [this, where_to = visit.url] {
                if (std::optional<net::Url> const where = net::parse_url(where_to))
                    open(*where);
            }));
        }
        items.push_back(std::move(past));
    }
    items.push_back(menu_item("Downloads", "Ctrl+J", [this] { open_own_page("about:downloads"); }));
    if (std::vector<std::pair<std::string, std::string>> const offered = docks_offered(); !offered.empty()) {
        // The extensions' side panels, the open one checked.
        MenuItem panels = menu_item("Side panels", {}, {});
        for (auto const& [id, title] : offered) {
            MenuItem row = menu_item(title, {}, [this, id] { toggle_dock_of(id); });
            row.checked = dock && dock->extension == id;
            panels.children.push_back(std::move(row));
        }
        items.push_back(std::move(panels));
    }
    {
        Tab const* const front = active_tab();
        int const now = front ? zoom_percent(*front) : default_zoom;
        MenuItem zoom = menu_item("Zoom (" + std::to_string(now) + "%)", {}, {});
        zoom.children.push_back(menu_item("Zoom in", "Ctrl++", [this] { step_zoom(+1); }, now < zoom_steps[std::size(zoom_steps) - 1]));
        zoom.children.push_back(menu_item("Zoom out", "Ctrl+-", [this] { step_zoom(-1); }, now > zoom_steps[0]));
        zoom.children.push_back(menu_item("Actual size", "Ctrl+0", [this] { step_zoom(0); }, now != default_zoom));
        items.push_back(std::move(zoom));
    }
    items.push_back({});
    // What the reader sets once and leaves: under one row, so that the
    // menu stays short enough to hang under its button in a small window.
    // The page of them all comes first; under it, the few turned often.
    Settings const now_set = this->settings();
    MenuItem settings = menu_item("Settings", {}, {});
    settings.children.push_back(menu_item("All settings", "Ctrl+,", [this] { open_settings(); }));
    settings.children.push_back({});
    if (!theme_presets.empty()) {
        MenuItem themes = menu_item("Themes", {}, {});
        for (Browser::ThemePreset const& preset : theme_presets) {
            MenuItem item = menu_item(preset.name, {}, [this, path = preset.path] { put_on_theme(path); });
            item.checked = preset.name == base_theme.name;
            themes.children.push_back(std::move(item));
        }
        themes.children.push_back({});
        themes.children.push_back(menu_item("More themes\xe2\x80\xa6", {}, [this] { open_themes_page(); }));
        settings.children.push_back(std::move(themes));
    }
    // The reader's extensions, beside their themes: the page that lists
    // them and installs more.
    settings.children.push_back(menu_item("Add-ons", {}, [this] { open_own_page("about:addons"); }));
    // What the reader has said of each site's notifications, to be
    // changed or taken back: a row a site, there once one has an answer.
    if (!notification_sites.empty()) {
        MenuItem notifications = menu_item("Notifications", {}, {});
        for (auto const& [site, allowed] : notification_sites) {
            MenuItem row = menu_item(site_shown(site) + (allowed ? ": allowed" : ": blocked"), {}, {});
            MenuItem allow = menu_item("Allow", {}, [this, site] { set_notification_site(site, true); });
            allow.checked = allowed;
            MenuItem block = menu_item("Block", {}, [this, site] { set_notification_site(site, false); });
            block.checked = !allowed;
            row.children.push_back(std::move(allow));
            row.children.push_back(std::move(block));
            row.children.push_back(menu_item("Ask again", {}, [this, site] { set_notification_site(site, std::nullopt); }));
            notifications.children.push_back(std::move(row));
        }
        settings.children.push_back(std::move(notifications));
    }
    // The switch for a graphics driver that decodes video badly: videos
    // opened after it is turned are decoded the other way.
    {
        MenuItem hardware = menu_item("Hardware video decoding", {}, [this] {
            Settings changed = this->settings();
            changed.hardware_video_decoding = !changed.hardware_video_decoding;
            settings_store->set(changed);
            take_settings();
        });
        hardware.checked = now_set.hardware_video_decoding;
        settings.children.push_back(std::move(hardware));
    }
    // Global Privacy Control: the requests from here on carry it, or not.
    {
        MenuItem gpc = menu_item("Tell sites not to sell or share my data", {}, [this] {
            Settings changed = this->settings();
            changed.global_privacy_control = !changed.global_privacy_control;
            settings_store->set(changed);
            take_settings();
        });
        gpc.checked = now_set.global_privacy_control;
        settings.children.push_back(std::move(gpc));
    }
    // The search engine words typed into the address bar go to: the
    // page where it is chosen.
    settings.children.push_back(menu_item("Search engine: " + (now_set.search_url.empty() ? std::string("none chosen") : now_set.search_name), {},
        [this] { open_own_page("about:search"); }));
    // A plugged-in security key's PIN and passkeys; not while a page's
    // request has the keys.
    settings.children.push_back(menu_item("Security keys", {}, [this] { key_settings.open(); }, security_keys->active() == 0));
    items.push_back(std::move(settings));
    items.push_back(menu_item("Command palette", "Ctrl+Shift+P", [this] { open_palette({}); }));
    items.push_back({});
    MenuItem tools_row = menu_item("Developer tools", "F12", [this] { toggle_devtools(); });
    tools_row.checked = devtools_open;
    items.push_back(std::move(tools_row));
    items.push_back(menu_item("View page source", "Ctrl+U", [this] { view_source(); }, can_view_source()));
    items.push_back({});
    items.push_back(menu_item("About Sashfold", {}, [this] {
        if (std::optional<net::Url> const about = net::parse_url("about:sashfold"))
            open_tab_in({}, *about);
    }));
    items.push_back(menu_item("Quit", "Ctrl+Shift+Q", [this] { request_close_window(); }));
    open_menu(std::move(items), c.menu_button.right(), c.menu_button.bottom() + theme.border_width, true);
    main_menu_open = !menus.empty();
}

void Browser::Impl::open_menu_by_keyboard()
{
    ChromeLayout const c = layout_chrome();
    if (address_focus) {
        open_address_menu(c.address.x + theme.padding, c.address.bottom());
    } else if (std::optional<Rect> const field = tab_with_focused_control() ? text_input_area() : std::nullopt;
               field && c.content.contains(field->x, field->y)) {
        open_content_menu(field->x, field->y, false);
    } else {
        open_content_menu(c.content.x + theme.padding, c.content.y + theme.padding, false);
    }
}

void Browser::Impl::open_menu_at(int x, int y, bool regardless)
{
    hints_active = false;
    if (palette_open) {
        close_palette(); // a press outside it, as any other
        return;
    }
    switch (hover) {
    case Hover::Tab:
    case Hover::TabClose: open_tab_menu(hover_index, x, y); break;
    case Hover::ExtensionButton: open_extension_button_menu(hover_index, x, y); break;
    case Hover::Address: open_address_menu(x, y); break;
    case Hover::Bookmark: open_bookmark_menu(hover_index, x, y); break;
    case Hover::Star:
    case Hover::BookmarksOverflow:
    case Hover::BookmarksBar: open_bookmarks_bar_menu(x, y); break;
    case Hover::Content: open_content_menu(x, y, regardless); break;
    default: break;
    }
}

}
