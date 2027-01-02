#include "ui/BrowserImpl.h"

#include "platform/ReadFile.h"

namespace sashfold::ui {

void Browser::Impl::restyle_control(dom::Element const& control)
{
    const_cast<dom::Element&>(control).mark_style_self();
    control.document().note_state_change();
}

void Browser::Impl::restyle_value(Tab& tab, dom::Element const& control)
{
    // (And where the field's direction is that of what is typed.)
    if ((tab.style_set && tab.style_set->uses().control_values) || dom::dir_state(control) == dom::DirState::Auto)
        restyle_control(control);
}

void Browser::Impl::commit_text_change(Tab& tab)
{
    dom::Element const* const edited = std::exchange(tab.controls.edited, nullptr);
    if (!edited || !tab.document)
        return;
    std::string const before = std::move(tab.controls.value_before_edits);
    tab.controls.value_before_edits.clear();
    if (layout::control_value(*edited, &tab.controls) == before)
        return;
    if (bindings::Realm* const realm = tab.realm ? realm_for(tab, *edited) : nullptr) {
        realm->dispatch_event(const_cast<dom::Element*>(edited), "change", bindings::Realm::EventInit { true, false, false });
        ensure_fresh(tab);
    }
}

void Browser::Impl::focus_control(Tab& tab, dom::Element const* control, bool visible)
{
    // What the reader typed in the control being left is committed
    // first: change comes before blur.
    if (tab.controls.edited && tab.controls.edited != control)
        commit_text_change(tab);
    dom::Element const* const previous = tab.controls.focused;
    if (previous == control) {
        if (control)
            control->document().set_focused(control, visible);
        return;
    }
    if (control)
        tab.focus_start = nullptr; // Tab goes on from the focus now
    // The focus update steps (HTML §6.6.4), each in its own document's
    // realm: the old chain is unfocused and hears blur and focusout while
    // the viewport has the focus, then the new chain is focused and hears
    // focus and focusin; the relatedTarget is the other element, where
    // both are in one document. Up the frame tree each frame's container
    // is its document's focused element (§6.6.1, the focus chain). A
    // listener that moves the focus meanwhile has the last word.
    if (previous) {
        for (dom::Element const* at = previous; at; at = frame_holding_in(tab.frames, at->document()))
            at->document().set_focused(nullptr, false);
        tab.controls.focused = nullptr;
        bindings::Realm* const from = previous->is_connected() ? realm_for(tab, *previous) : nullptr;
        if (from) {
            from->blurred(*previous, control);
            if (tab.controls.focused)
                return;
        }
    }
    if (!control)
        return;
    tab.controls.focused = control;
    control->document().set_focused(control, visible);
    for (dom::Element const* at = frame_holding_in(tab.frames, control->document()); at; at = frame_holding_in(tab.frames, at->document()))
        at->document().set_focused(at, false);
    if (bindings::Realm* const to = realm_for(tab, *control))
        to->focused(*control, previous);
}

std::string Browser::Impl::utf8_of(std::u32string const& text)
{
    std::string out;
    for (char32_t const c : text)
        append_utf8(out, c);
    return out;
}

void Browser::Impl::caret_to_end(Tab& tab, dom::Element const& control)
{
    if (layout::is_text_kind(layout::control_kind(control))) {
        std::size_t const length = field_text(tab, control).size();
        dom::forms::TextSelection end;
        end.start = end.end = length;
        state_of(tab, control).selection = end;
    }
}

platform::FileChoice Browser::Impl::file_choice_for(dom::Element const& control)
{
    platform::FileChoice choice;
    choice.multiple = control.has_attribute("multiple");
    choice.directory = control.has_attribute("webkitdirectory");
    choice.title = choice.directory ? "Select a folder to upload" : choice.multiple ? "Open files" : "Open";
    if (dom::Attr const* const accept = control.find_attribute("accept")) {
        platform::FileFilter all;
        all.name = "Accepted files";
        std::string token;
        std::vector<std::string> tokens;
        for (char const c : accept->value + ",") {
            if (c == ',') {
                std::size_t from = 0;
                std::size_t to = token.size();
                while (from < to && (token[from] == ' ' || token[from] == '\t'))
                    ++from;
                while (to > from && (token[to - 1] == ' ' || token[to - 1] == '\t'))
                    --to;
                std::string trimmed = token.substr(from, to - from);
                for (char& ch : trimmed)
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (!trimmed.empty())
                    tokens.push_back(trimmed);
                token.clear();
            } else {
                token += c;
            }
        }
        for (std::string const& accepted : tokens) {
            platform::FileFilter one;
            if (accepted.front() == '.') {
                one.name = accepted.substr(1) + " files";
                one.patterns.push_back("*" + accepted);
                all.patterns.push_back("*" + accepted);
            } else if (accepted.find('/') != std::string::npos) {
                one.name = accepted == "image/*" ? "Images" : accepted == "video/*" ? "Videos" : accepted == "audio/*" ? "Audio" : accepted;
                one.mime_types.push_back(accepted);
                all.mime_types.push_back(accepted);
                // The common item dialog filters by pattern alone.
                for (std::string const& pattern : platform::patterns_for_type(accepted)) {
                    one.patterns.push_back(pattern);
                    all.patterns.push_back(pattern);
                }
            } else {
                continue;
            }
            choice.filters.push_back(std::move(one));
        }
        if (choice.filters.size() > 1)
            choice.filters.insert(choice.filters.begin(), std::move(all));
    }
    return choice;
}

void Browser::Impl::choose_files(Tab& tab, dom::Element const& control)
{
    if (dom::forms::actually_disabled(control))
        return;
    platform::FileChoice const choice = file_choice_for(control);
    asks::ChooseFiles asked;
    asked.number = ++last_files_asked;
    asked.multiple = choice.multiple;
    asked.directory = choice.directory;
    for (platform::FileFilter const& one : choice.filters)
        asked.filters.push_back({ one.name, one.patterns, one.mime_types });
    files_asked[asked.number] = { &control, tab.document_id };
    ask_for_files(index_of(tab), asked);
}

void Browser::Impl::ask_for_files(std::size_t tab, asks::ChooseFiles const& asked)
{
    if (engine_self)
        ask_shell(asked);
    else
        open_file_chooser(tab, asked);
}

platform::FileChoice Browser::Impl::choice_of(asks::ChooseFiles const& asked)
{
    using For = asks::ChooseFiles::For;
    platform::FileChoice choice;
    switch (asked.what) {
    case For::Input:
        choice.multiple = asked.multiple;
        choice.directory = asked.directory;
        choice.title = choice.directory ? "Select a folder to upload" : choice.multiple ? "Open files" : "Open";
        for (asks::ChooseFiles::Filter const& one : asked.filters)
            choice.filters.push_back({ one.name, one.patterns, one.mime_types });
        break;
    case For::BookmarksFile:
        choice.title = "Choose a bookmarks file";
        choice.filters.push_back(platform::FileFilter { "Bookmarks files", { "*.html", "*.htm", "*.json", "*.jsonlz4" }, { "text/html", "application/json" } });
        break;
    case For::DownloadsFolder:
        choice.title = "Choose where downloads are saved";
        choice.directory = true;
        break;
    case For::Extension:
        choice.title = "Choose an extension";
        choice.filters.push_back(platform::FileFilter { "Extensions", { "*.xpi", "*.crx", "*.zip" },
            { "application/x-xpinstall", "application/x-chrome-extension", "application/zip" } });
        break;
    case For::ExtensionFolder:
        choice.title = "Choose an extension's folder";
        choice.directory = true;
        break;
    case For::Wallpaper:
        choice.title = "Choose a wallpaper";
        choice.filters.push_back(platform::FileFilter { "Pictures and videos",
            { "*.png", "*.apng", "*.jpg", "*.jpeg", "*.gif", "*.webp", "*.bmp", "*.svg", "*.mp4", "*.m4v", "*.webm" },
            { "image/png", "image/apng", "image/jpeg", "image/gif", "image/webp", "image/bmp", "image/svg+xml", "video/mp4", "video/x-m4v",
                "video/webm" } });
        break;
    case For::WallpaperFolder:
        choice.title = "Choose a folder of wallpapers";
        choice.directory = true;
        break;
    }
    return choice;
}

std::string Browser::Impl::chosen_address(asks::ChooseFiles::For what, std::string const& path)
{
    using For = asks::ChooseFiles::For;
    switch (what) {
    case For::Input: break;
    case For::BookmarksFile: return bookmarks_import_address(path);
    case For::DownloadsFolder: return "about:settings?set=downloads-folder&to=" + encode_query_value(path);
    case For::Extension:
    case For::ExtensionFolder: return addons_install_address(path);
    case For::Wallpaper: return "about:newtab?customize=1&set=new-tab-wallpaper-picture&to=" + encode_query_value(path);
    case For::WallpaperFolder: return "about:newtab?customize=1&set=new-tab-wallpaper-folder&to=" + encode_query_value(path);
    }
    return {};
}

void Browser::Impl::open_file_chooser(std::size_t tab, asks::ChooseFiles const& asked)
{
    if (tab >= tabs.size())
        return;
    if (open_chooser) {
        // One at a time: the page is told that nobody was asked.
        if (asked.what == asks::ChooseFiles::For::Input) {
            if (tabs[tab].engine)
                tell_page(tabs[tab], news::FilesChosen { asked.number, std::nullopt });
            else
                files_answered(asked.number, std::nullopt);
        }
        return;
    }
    platform::FileChoice choice = choice_of(asked);
    // The desktop's chooser; where there is none written, the window's own.
    std::unique_ptr<platform::FileChooser> chooser = file_chooser ? file_chooser(choice) : nullptr;
    if (!chooser)
        chooser = make_builtin_chooser(choice);
    open_chooser = OpenChooser { tab_id(tabs[tab]), asked.what, asked.number, std::move(chooser), std::move(choice), 0 };
}

void Browser::Impl::ask_where_to_save(std::uint64_t id)
{
    if (id == 0)
        return;
    if (engine_self) {
        ask_shell(asks::AskWhereToSave { id }); // which knows whether the reader wants to be asked
        return;
    }
    if (!settings().ask_where_to_save)
        return;
    saves_to_ask.push_back(id);
    open_next_save_chooser();
}

void Browser::Impl::open_next_save_chooser()
{
    while (!open_chooser && !saves_to_ask.empty()) {
        std::uint64_t const id = saves_to_ask.front();
        saves_to_ask.pop_front();
        std::optional<DownloadEntry> const listed = download_list->find(id);
        if (!listed || !file_chooser)
            continue;
        platform::FileChoice choice;
        choice.title = "Save " + listed->file_name;
        choice.save = true;
        choice.suggested_name = listed->file_name;
        choice.folder = last_save_folder.empty() ? downloads_directory : last_save_folder;
        std::unique_ptr<platform::FileChooser> chooser = file_chooser(choice);
        if (!chooser)
            continue;
        open_chooser = OpenChooser { 0, asks::ChooseFiles::For::Input, 0, std::move(chooser), std::move(choice), id };
    }
}

bool Browser::Impl::hear_chooser()
{
    if (!open_chooser) {
        open_next_save_chooser();
        return false;
    }
    if (open_chooser->download != 0) {
        std::optional<std::vector<std::string>> const place = open_chooser->chooser->take_result();
        bool const none_here = !place && open_chooser->chooser->unavailable();
        if (!place && !none_here)
            return false;
        std::uint64_t const id = open_chooser->download;
        open_chooser.reset();
        if (none_here) {
            // No chooser on this desktop: the file is in the downloads folder.
        } else if (place->empty()) {
            // Given up: off the list, and what had arrived of it deleted —
            // the whole file too, where it had all come before the answer.
            std::optional<DownloadEntry> const listed = download_list->find(id);
            download_manager->remove(id);
            if (listed && listed->state == DownloadState::Done && !listed->path.empty()) {
                std::error_code error;
                std::filesystem::remove(listed->path, error);
            }
            if (Tab* const front = active_tab())
                say_status(*front, "Download canceled");
        } else if (download_manager->set_destination(id, place->front())) {
            last_save_folder = std::filesystem::path(place->front()).parent_path().string();
        } else if (Tab* const front = active_tab()) {
            say_status(*front, "The file could not be saved to " + place->front() + ": it is in the downloads folder");
        }
        dirty.mark();
        open_next_save_chooser();
        return true;
    }
    bool heard = false;
    if (builtin_chooser && builtin_chooser->poll()) {
        dirty.mark();
        heard = true;
    }
    std::optional<std::vector<std::string>> paths = open_chooser->chooser->take_result();
    if (!paths && open_chooser->chooser->unavailable()) {
        // No chooser on this desktop (no portal): the window's own.
        open_chooser->chooser = make_builtin_chooser(open_chooser->choice);
        return true;
    }
    if (!paths)
        return heard;
    std::uint64_t const asker = open_chooser->tab;
    asks::ChooseFiles::For const what = open_chooser->what;
    std::uint64_t const number = open_chooser->number;
    if (builtin_chooser) {
        builtin_chooser_folder = builtin_chooser->folder();
        builtin_chooser = nullptr;
        dirty.mark();
    }
    open_chooser.reset();
    auto const holder = std::find_if(tabs.begin(), tabs.end(), [asker](Tab const& tab) { return tab.id == asker; });
    if (holder == tabs.end())
        return true;
    if (what != asks::ChooseFiles::For::Input) {
        // Asked for by a page of the browser's own: what was chosen is
        // named to the page, which acts on it.
        if (!paths->empty()) {
            if (std::optional<net::Url> const answer = net::parse_url(chosen_address(what, paths->front())))
                queue(static_cast<std::size_t>(holder - tabs.begin()), *answer, Mode::Replace);
        }
        return true;
    }
    std::shared_ptr<Engine> const engine = holder->engine;
    if (!engine) {
        files_answered(number, files_at(*paths));
        return true;
    }
    std::error_code error;
    bool const a_folder = std::any_of(paths->begin(), paths->end(), [&](std::string const& path) { return std::filesystem::is_directory(path, error); });
    if (engine->threaded && a_folder) {
        // There may be any number of files under it: looked for on a thread
        // of their own, which tells the page.
        ++*folders_being_read;
        std::shared_ptr<void> const reading(nullptr, [count = folders_being_read](void*) { --*count; });
        bool const begun = errands->submit([weak = std::weak_ptr<Engine>(engine), number, chosen = std::move(*paths), reading] {
            FilesFound const found = files_at(chosen);
            std::shared_ptr<Engine> const page_of = weak.lock();
            if (!page_of)
                return;
            {
                std::vector<std::uint8_t> bytes = news::encode(files_told(number, found, *page_of->given));
                std::lock_guard<std::mutex> const lock(page_of->mutex);
                if (page_of->line) {
                    page_of->tell_away(&bytes, false, std::nullopt);
                    return;
                }
                page_of->jobs.push_back([bytes = std::move(bytes)](Browser& page) { page.m_impl->hear_news(page, bytes); });
                page_of->last_job_is_a_move = false;
            }
            page_of->wake.notify_one();
        });
        static_cast<void>(begun);
        return true;
    }
    tell_page(*holder, files_told(number, files_at(*paths), *engine->given));
    return true;
}

Browser::Impl::FilesFound Browser::Impl::files_at(std::vector<std::string> const& paths)
{
    FilesFound found;
    for (std::string const& path : paths) {
        std::error_code error;
        std::filesystem::path const at(path);
        // One that cannot be read would reach the site as an empty file.
        if (!can_be_read(path)) {
            found.unreadable.push_back(at.filename().string());
            continue;
        }
        if (!std::filesystem::is_directory(at, error)) {
            found.files.push_back(chosen_file(path));
            continue;
        }
        // A folder (webkitdirectory): its files, under it.
        for (auto it = std::filesystem::recursive_directory_iterator(at, std::filesystem::directory_options::skip_permission_denied, error);
             !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
            if (!it->is_regular_file(error) || !can_be_read(it->path().string()))
                continue;
            dom::forms::ChosenFile file = chosen_file(it->path().string());
            file.relative = (at.filename() / std::filesystem::relative(it->path(), at, error)).generic_string();
            found.files.push_back(std::move(file));
        }
    }
    return found;
}

news::FilesChosen Browser::Impl::files_told(std::uint64_t number, FilesFound const& found, chosen::Given& given)
{
    news::FilesChosen told { number, std::vector<chosen::File> {}, found.unreadable };
    for (dom::forms::ChosenFile const& file : found.files)
        told.files->push_back(given.give(file, chosen::Given::By::Input));
    return told;
}

std::vector<dom::forms::ChosenFile> Browser::Impl::files_taken(std::vector<chosen::File> told) const
{
    std::shared_ptr<chosen::Opener const> const opener = engine_self->away ? engine_self->away->given() : engine_self->given;
    std::vector<dom::forms::ChosenFile> files;
    for (chosen::File& one : told)
        files.push_back(chosen::taken(std::move(one), opener));
    return files;
}

void Browser::Impl::files_answered(std::uint64_t number, std::optional<FilesFound> found)
{
    auto const asked = files_asked.find(number);
    if (asked == files_asked.end())
        return;
    FilesAsked const its = std::move(asked->second);
    files_asked.erase(asked);
    if (!found)
        return;
    // For the document that asked, not for one that has come after it.
    for (Tab& tab : tabs) {
        if (tab.document_id == its.document && holds_control(tab, its.control)) {
            files_chosen(its.control, std::move(*found));
            return;
        }
    }
}

void Browser::Impl::files_chosen(dom::Element const* control, FilesFound found)
{
    Tab* holder = nullptr;
    for (Tab& tab : tabs) {
        if (holds_control(tab, control)) {
            holder = &tab;
            break;
        }
    }
    if (!holder)
        return;
    Tab& tab = *holder;
    dom::Element& target = const_cast<dom::Element&>(*control);
    bindings::Realm* const realm = tab.realm ? realm_for(tab, *control) : nullptr;
    script_started = std::chrono::steady_clock::now();
    for (std::string const& name : found.unreadable)
        say_status(tab, "The file cannot be read: " + name);
    std::vector<dom::forms::ChosenFile> files = std::move(found.files);
    if (files.empty()) {
        if (realm)
            realm->dispatch_event(&target, "cancel", bindings::Realm::EventInit { true, false, false });
        ensure_fresh(tab);
        dirty.mark();
        return;
    }
    layout::ControlState& state = state_of(tab, *control);
    bool const same = files.size() == state.files.size()
        && std::equal(files.begin(), files.end(), state.files.begin(), chosen::same);
    state.files = std::move(files);
    ++state.files_version;
    restyle_control(*control);
    relayout(tab);
    dirty.mark();
    if (realm && !same) {
        realm->dispatch_event(&target, "input", bindings::Realm::EventInit { true, false, true });
        realm->dispatch_event(&target, "change", bindings::Realm::EventInit { true, false, false });
    }
    ensure_fresh(tab);
}

bool Browser::Impl::can_be_read(std::string const& path)
{
    std::error_code error;
    std::filesystem::file_status const what = std::filesystem::status(path, error);
    if (std::filesystem::is_directory(what))
        return true;
    std::FILE* const file = std::filesystem::is_regular_file(what) ? platform::open_to_read(path) : nullptr;
    if (file == nullptr)
        return false;
    std::fclose(file);
    return true;
}

dom::forms::ChosenFile Browser::Impl::chosen_file(std::string const& path)
{
    dom::forms::ChosenFile file;
    std::filesystem::path const at(path);
    file.name = at.filename().string();
    std::error_code error;
    std::uintmax_t const size = std::filesystem::file_size(at, error);
    file.size = error ? 0 : static_cast<std::uint64_t>(size);
    double const modified = dom::forms::file_modified_seconds(path);
    file.modified = std::max(0.0, modified);
    file.file = dom::forms::file_on_disk(path, file.size, modified);
    file.type = platform::type_of_file(file.name);
    return file;
}

dom::forms::TextSelection Browser::Impl::field_selection(Tab& tab, dom::Element const& control)
{
    std::size_t const length = field_text(tab, control).size();
    auto const it = tab.controls.states.find(&control);
    return it == tab.controls.states.end() ? dom::forms::TextSelection {}.clamped(length) : it->second.selection_in(length);
}

void Browser::Impl::set_field_selection(Tab& tab, dom::Element const& control, dom::forms::TextSelection selection, bool tell_select,
    bool keep_goal)
{
    std::size_t const length = field_text(tab, control).size();
    layout::ControlState& state = state_of(tab, control);
    dom::forms::TextSelection const before = state.selection_in(length);
    selection = selection.clamped(length);
    state.selection = selection;
    if (!keep_goal)
        state.goal_x.reset();
    if (before.same_range(selection))
        return;
    state.coalescing.clear(); // typing after a move is a step of its own
    if (tab.realm) {
        script_started = std::chrono::steady_clock::now();
        realm_for(tab, control)->text_control_selection_changed(const_cast<dom::Element&>(control), tell_select && !selection.collapsed());
    }
    relayout(tab);
    dirty.mark();
}

void Browser::Impl::select_all_in_control(Tab& tab)
{
    if (dom::Element const* const select = tab.controls.focused; select && select->is_html("select")) {
        // Every row of a list box that takes several.
        if (select->has_attribute("multiple"))
            choose_in_select(tab, *select, open_options(tab, *select));
        return;
    }
    dom::Element const& control = *tab.controls.focused;
    if (!layout::is_text_kind(layout::control_kind(control)))
        return;
    dom::forms::TextSelection all;
    all.end = field_text(tab, control).size();
    set_field_selection(tab, control, all);
}

bool Browser::Impl::spell_checked(dom::Element const& control)
{
    for (dom::Node const* node = &control; node; node = node->parent()) {
        if (!node->is_element())
            continue;
        if (dom::Attr const* const given = static_cast<dom::Element const*>(node)->find_attribute("spellcheck")) {
            std::string value = given->value;
            for (char& c : value)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (value == "false")
                return false;
            if (value == "true" || value.empty())
                break;
        }
    }
    if (control.is_html("textarea"))
        return true;
    if (!control.is_html("input"))
        return false;
    std::string const type = dom::forms::input_type(control);
    return type == "text" || type == "search";
}

void Browser::Impl::spell_check_control(Tab& tab, dom::Element const& control)
{
    if (!spell || !layout::is_text_kind(layout::control_kind(control)))
        return;
    layout::ControlState& state = state_of(tab, control);
    std::vector<std::pair<std::size_t, std::size_t>> found;
    if (spell->ready() && spell_checked(control))
        found = spell->misspelled(field_text(tab, control));
    if (found != state.misspelled) {
        state.misspelled = std::move(found);
        relayout(tab);
        dirty.mark();
    }
}

void Browser::Impl::add_spelling_rows(std::vector<MenuItem>& items)
{
    if (!spell)
        return;
    items.push_back({});
    MenuItem toggle = menu_item("Check spelling", {}, [this] {
        spell->set_enabled(!spell->enabled());
        spelling_changed();
    });
    toggle.checked = spell->enabled();
    items.push_back(std::move(toggle));
    MenuItem languages = menu_item("Languages", {}, [] {});
    std::string const current = spell->language();
    for (std::string const& language : spell->languages()) {
        MenuItem each = menu_item(language, {}, [this, language] {
            spell->set_language(language);
            spelling_changed();
        });
        each.checked = language == current;
        languages.children.push_back(std::move(each));
    }
    if (languages.children.empty())
        languages.enabled = false;
    items.push_back(std::move(languages));
}

void Browser::Impl::spelling_changed()
{
    for (Tab& each : tabs) {
        each.editor_spelled_host = nullptr;
        if (each.document && each.controls.focused)
            spell_check_control(each, *each.controls.focused);
    }
    dirty.mark();
}

bool Browser::Impl::editor_spell_checked(dom::Element const& host)
{
    for (dom::Node const* node = &host; node; node = node->parent()) {
        if (!node->is_element())
            continue;
        if (dom::Attr const* const given = static_cast<dom::Element const*>(node)->find_attribute("spellcheck")) {
            std::string value = given->value;
            for (char& c : value)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (value == "false")
                return false;
            if (value == "true" || value.empty())
                return true;
        }
    }
    return true;
}

bool Browser::Impl::runs_inline(dom::Element const& element)
{
    static constexpr std::string_view inline_tags[] = { "a", "abbr", "b", "bdi", "bdo", "cite", "code", "data", "dfn", "em", "font",
        "i", "kbd", "mark", "q", "s", "samp", "small", "span", "strike", "strong", "sub", "sup", "time", "u", "var" };
    for (std::string_view const tag : inline_tags) {
        if (element.is_html(tag))
            return true;
    }
    return false;
}

std::uint32_t Browser::Impl::utf16_units_of(std::u32string_view text)
{
    std::uint32_t units = 0;
    for (char32_t const c : text)
        units += c >= 0x10000 ? 2 : 1;
    return units;
}

bool Browser::Impl::refresh_editor_spelling(Tab& tab)
{
    std::optional<EditingFocus> const editing = editing_focus(tab);
    dom::Element const* const host = editing ? editing->host : nullptr;
    bool const checking = host && spell && spell->ready() && editor_spell_checked(*host);
    std::uint64_t const tree = checking ? editing->realm->tree_mutation_count() : 0;
    std::uint64_t const selection = checking ? editing->realm->selection_version() : 0;
    if (!checking) {
        if (tab.editor_misspelled.empty() && !tab.editor_spelled_host)
            return false;
        tab.editor_misspelled.clear();
        tab.editor_spelled_host = nullptr;
        return true;
    }
    if (host == tab.editor_spelled_host && tree == tab.editor_spelled_tree && selection == tab.editor_spelled_selection)
        return false;
    tab.editor_spelled_host = host;
    tab.editor_spelled_tree = tree;
    tab.editor_spelled_selection = selection;
    struct Piece {
        dom::Node const* node;
        std::size_t start;
        std::u32string text;
    };
    std::vector<Piece> pieces;
    std::u32string joined;
    auto const cut = [&joined] {
        if (!joined.empty() && joined.back() != U'\n')
            joined.push_back(U'\n');
    };
    auto const walk = [&](auto const& self, dom::Node const& node) -> void {
        if (joined.size() > 500000)
            return; // a book in one editor: what is past this is left unmarked
        if (node.is_text()) {
            std::u32string text = decode_utf8(data_of(node));
            pieces.push_back({ &node, joined.size(), text });
            joined += text;
            return;
        }
        if (!node.is_element())
            return;
        auto const& element = static_cast<dom::Element const&>(node);
        bool const block = !runs_inline(element);
        if (block)
            cut();
        for (dom::Node const* child : node.children())
            self(self, *child);
        if (block)
            cut();
    };
    walk(walk, *host);
    // The caret, as a place in the joined text.
    std::optional<std::size_t> caret_at;
    if (std::optional<bindings::Realm::SelectionPoints> const points = editing->realm->selection();
        points && points->focus && points->anchor == points->focus && points->anchor_offset == points->focus_offset) {
        for (Piece const& piece : pieces) {
            if (piece.node == points->focus)
                caret_at = piece.start + code_points_in(data_of(*piece.node), points->focus_offset);
        }
    }
    std::vector<Tab::EditorMisspelling> found;
    for (auto const& [start, end] : spell->misspelled(joined)) {
        if (caret_at && *caret_at > start && *caret_at <= end)
            continue;
        for (Piece const& piece : pieces) {
            std::size_t const from = std::max(start, piece.start);
            std::size_t const to = std::min(end, piece.start + piece.text.size());
            if (from >= to)
                continue;
            std::u32string_view const text = piece.text;
            found.push_back({ piece.node, utf16_units_of(text.substr(0, from - piece.start)), utf16_units_of(text.substr(0, to - piece.start)),
                joined.substr(start, end - start) });
        }
    }
    bool const changed = found.size() != tab.editor_misspelled.size()
        || !std::equal(found.begin(), found.end(), tab.editor_misspelled.begin(), [](auto const& a, auto const& b) {
               return a.node == b.node && a.from == b.from && a.to == b.to;
           });
    tab.editor_misspelled = std::move(found);
    return changed;
}

void Browser::Impl::paint_waves(Bitmap& content, std::vector<layout::TextRun const*> const& runs, TextPosition start, TextPosition end,
    float offset_x, float scroll_y, float scale)
{
    for (std::size_t i = start.run; i <= end.run && i < runs.size(); ++i) {
        layout::TextRun const& run = *runs[i];
        std::size_t const from = i == start.run ? std::min(start.offset, run.text.size()) : 0;
        std::size_t const to = i == end.run ? std::min(end.offset, run.text.size()) : run.text.size();
        if (to <= from)
            continue;
        text::FaceMetrics const metrics = run_metrics(run);
        int const x0 = static_cast<int>(std::lround(offset_x + run.x + prefix_width(run, from)));
        int const x1 = static_cast<int>(std::lround(offset_x + run.x + prefix_width(run, to)));
        int const top = static_cast<int>(std::lround(run.baseline_y + std::max(1.0f, metrics.descent * 0.25f) - scroll_y));
        // As the fields' (paint::Painter): a period of four device px, two tall.
        int const unit = std::max(1, static_cast<int>(std::lround(scale)));
        int const period = 4 * unit;
        for (int x = x0; x < x1; ++x) {
            int const phase = (x - x0) % period;
            int const rise = phase < period / 2 ? phase : period - phase;
            content.fill_rect(Rect { x, top + unit * 2 - rise * unit * 2 / std::max(1, period / 2), 1, unit }, Color::rgb(0xe0, 0x1b, 0x24));
        }
    }
}

void Browser::Impl::hear_spell()
{
    if (!engine_self)
        tell_spelling();
    if (!spell || !spell->ready() || spell->version() == spell_seen)
        return;
    spell_seen = spell->version();
    for (Tab& tab : tabs) {
        tab.editor_spelled_host = nullptr;
        if (tab.document && tab.controls.focused)
            spell_check_control(tab, *tab.controls.focused);
    }
    dirty.mark();
}

std::optional<std::size_t> Browser::Impl::max_length_of(dom::Element const& control)
{
    dom::Attr const* const limit = control.find_attribute("maxlength");
    if (!limit || (control.is_html("input") && dom::forms::input_type(control) == "number"))
        return std::nullopt;
    char* end = nullptr;
    long const value = std::strtol(limit->value.c_str(), &end, 10);
    if (end == limit->value.c_str() || value < 0)
        return std::nullopt;
    return static_cast<std::size_t>(value);
}

bool Browser::Impl::field_edit(Tab& tab, dom::Element const& control, std::string_view input_type, std::size_t start, std::size_t end,
    std::u32string with, bool select_inserted)
{
    if (control.has_attribute("disabled") || control.has_attribute("readonly"))
        return false;
    std::u32string text = field_text(tab, control);
    start = std::min(start, text.size());
    end = std::clamp(end, start, text.size());
    if (control.is_html("input") && dom::forms::input_type(control) == "number")
        with = field_edit::fit_for_number(text, start, end, with);
    if (!with.empty())
        with = std::u32string(field_edit::within_max_length(text, start, end, with, max_length_of(control)));
    if (start == end && with.empty())
        return false;
    // The first edit since the value was committed: what it was is
    // kept, for the change event owed when the reader is done.
    if (tab.controls.edited != &control) {
        commit_text_change(tab);
        tab.controls.edited = &control;
        tab.controls.value_before_edits = layout::control_value(control, &tab.controls);
    }
    bindings::Realm* const realm = tab.realm ? realm_for(tab, control) : nullptr;
    bindings::InputInit init;
    init.input_type = std::string(input_type);
    if (input_type.starts_with("insert") && input_type != "insertLineBreak")
        init.data = utf8_of(with);
    dom::Element& target = const_cast<dom::Element&>(control);
    if (realm) {
        script_started = std::chrono::steady_clock::now();
        bool const proceed = realm->dispatch_input_event(target, "beforeinput", init);
        ensure_fresh(tab);
        if (!proceed || !tab.document) {
            dirty.mark();
            return false;
        }
        // The page may have moved the value under the edit: it is made
        // to the value as it stands, held within it.
        text = field_text(tab, control);
        start = std::min(start, text.size());
        end = std::clamp(end, start, text.size());
    }
    layout::ControlState& state = state_of(tab, control);
    // A run of typing, or of deleting backward, is one step to undo.
    bool const joins = (input_type == "insertText" || input_type == "deleteContentBackward") && state.coalescing == input_type;
    if (!joins) {
        state.undo.push_back({ utf8_of(text), state.selection_in(text.size()) });
        if (state.undo.size() > 100)
            state.undo.erase(state.undo.begin());
    }
    state.redo.clear();
    field_edit::Edit const edit = field_edit::replace(text, start, end, with);
    state.value = utf8_of(edit.text);
    note_reader_input(control, *state.value);
    dom::forms::TextSelection after;
    after.start = select_inserted ? start : edit.caret;
    after.end = edit.caret;
    state.selection = after;
    state.goal_x.reset();
    state.coalescing = std::string(input_type);
    restyle_value(tab, control);
    spell_check_control(tab, control);
    relayout(tab);
    dirty.mark();
    if (realm) {
        script_started = std::chrono::steady_clock::now();
        realm->dispatch_input_event(target, "input", init);
        realm->text_control_selection_changed(target, false);
        ensure_fresh(tab);
    }
    return true;
}

void Browser::Impl::note_reader_input(dom::Element const& control, std::string const& text)
{
    bool const unreadable = control.is_html("input") && !text.empty()
        && dom::forms::sanitize_value(control, dom::forms::input_type(control), text).empty();
    control.set_reader_input(unreadable ? dom::Element::ReaderInput::Unreadable : dom::Element::ReaderInput::Typed);
}

void Browser::Impl::field_history(Tab& tab, dom::Element const& control, bool undo)
{
    if (control.has_attribute("disabled") || control.has_attribute("readonly"))
        return;
    layout::ControlState& state = state_of(tab, control);
    std::vector<layout::ControlState::Step>& from = undo ? state.undo : state.redo;
    if (from.empty())
        return;
    bindings::Realm* const realm = tab.realm ? realm_for(tab, control) : nullptr;
    bindings::InputInit init;
    init.input_type = undo ? "historyUndo" : "historyRedo";
    dom::Element& target = const_cast<dom::Element&>(control);
    if (realm) {
        script_started = std::chrono::steady_clock::now();
        bool const proceed = realm->dispatch_input_event(target, "beforeinput", init);
        ensure_fresh(tab);
        if (!proceed || !tab.document) {
            dirty.mark();
            return;
        }
    }
    layout::ControlState& now = state_of(tab, control);
    std::vector<layout::ControlState::Step>& source = undo ? now.undo : now.redo;
    if (source.empty())
        return;
    layout::ControlState::Step const step = source.back();
    source.pop_back();
    std::u32string const text = field_text(tab, control);
    (undo ? now.redo : now.undo).push_back({ utf8_of(text), now.selection_in(text.size()) });
    now.value = step.value;
    note_reader_input(control, step.value);
    now.selection = step.selection;
    now.coalescing.clear();
    now.goal_x.reset();
    restyle_value(tab, control);
    relayout(tab);
    dirty.mark();
    if (realm) {
        script_started = std::chrono::steady_clock::now();
        realm->dispatch_input_event(target, "input", init);
        realm->text_control_selection_changed(target, false);
        ensure_fresh(tab);
    }
}

std::optional<Browser::Impl::FieldBox> Browser::Impl::field_box(Tab& tab, dom::Element const& control)
{
    std::vector<FrameStep> const chain = frames_to(tab, frame_holding_in(tab.frames, control.document()));
    layout::Fragment const& root = chain.empty() ? tab.layout.root : chain.back().view->layout.root;
    auto const [ox, oy] = origin_of(chain);
    layout::Fragment const* const box = fragment_for(root, &control);
    if (!box || !box->control)
        return std::nullopt;
    return FieldBox { box, static_cast<float>(ox), static_cast<float>(oy) };
}

std::pair<float, float> Browser::Impl::field_point(Tab& tab, FieldBox const& box, int x, int y)
{
    ChromeLayout const c = layout_chrome();
    return { static_cast<float>(x - c.content.x) - box.ox, static_cast<float>(y - c.content.y + tab.scroll_y) - box.oy };
}

std::size_t Browser::Impl::nearest_stop(layout::Fragment::ControlBox::TextLine const& line, float x)
{
    std::size_t best = 0;
    float distance = std::numeric_limits<float>::max();
    for (std::size_t i = 0; i < line.stops.size(); ++i) {
        float const d = std::abs(line.stops[i] - x);
        if (d < distance) {
            distance = d;
            best = i;
        }
    }
    return line.from + best;
}

std::optional<std::size_t> Browser::Impl::field_index_at(Tab& tab, dom::Element const& control, int x, int y)
{
    std::optional<FieldBox> const box = field_box(tab, control);
    if (!box)
        return std::nullopt;
    std::vector<layout::Fragment::ControlBox::TextLine> const& lines = box->fragment->control->lines;
    if (lines.empty())
        return 0;
    auto const [px, py] = field_point(tab, *box, x, y);
    layout::Fragment::ControlBox::TextLine const* line = &lines.back();
    for (auto const& candidate : lines) {
        if (py < candidate.bottom) {
            line = &candidate;
            break;
        }
    }
    if (!line->stops.empty())
        return nearest_stop(*line, px);
    // A field without the focus has its lines but no stops: its text run
    // on the line is measured instead.
    for (layout::TextRun const& run : box->fragment->runs) {
        if (run.baseline_y < line->top || run.baseline_y > line->bottom + 1)
            continue;
        std::size_t best = 0;
        float distance = std::abs(run.x - px);
        for (std::size_t i = 1; i <= run.text.size(); ++i) {
            float const d = std::abs(run.x + prefix_width(run, i) - px);
            if (d < distance) {
                distance = d;
                best = i;
            }
        }
        return line->from + best;
    }
    return line->from;
}

std::optional<Rect> Browser::Impl::field_caret_rect(Tab& tab, dom::Element const& control, std::size_t at)
{
    std::optional<FieldBox> const box = field_box(tab, control);
    if (!box)
        return std::nullopt;
    layout::Fragment::ControlBox const& c = *box->fragment->control;
    layout::Fragment::ControlBox::TextLine const* line = line_holding(c, at);
    if (!line && !c.lines.empty() && at >= c.lines.back().to)
        line = &c.lines.back();
    float x = 0;
    float top = c.y;
    float tall = c.height;
    if (line) {
        top = line->top;
        tall = line->bottom - line->top;
        if (!line->stops.empty()) {
            x = line->stops[std::min(at - line->from, line->stops.size() - 1)];
        } else {
            x = c.x + 4;
            for (layout::TextRun const& run : box->fragment->runs) {
                if (run.baseline_y >= line->top && run.baseline_y <= line->bottom + 1) {
                    x = run.x + prefix_width(run, std::min(at - line->from, run.text.size()));
                    break;
                }
            }
        }
    } else {
        x = c.x + 4;
    }
    ChromeLayout const chrome = layout_chrome();
    return Rect { chrome.content.x + static_cast<int>(std::lround(x + box->ox)),
        chrome.content.y + static_cast<int>(std::lround(top + box->oy)) - tab.scroll_y, 1, std::max(1, static_cast<int>(std::lround(tall))) };
}

bool Browser::Impl::on_field_selection(Tab& tab, dom::Element const& control, int x, int y)
{
    std::optional<FieldBox> const box = field_box(tab, control);
    if (!box)
        return false;
    auto const [px, py] = field_point(tab, *box, x, y);
    for (layout::Fragment::ControlBox::Span const& span : box->fragment->control->selected) {
        if (px >= span.x0 && px < span.x1 && py >= span.top && py < span.bottom)
            return true;
    }
    return false;
}

layout::Fragment::ControlBox::TextLine const* Browser::Impl::line_holding(layout::Fragment::ControlBox const& box, std::size_t at)
{
    for (std::size_t i = 0; i < box.lines.size(); ++i) {
        auto const& line = box.lines[i];
        bool const last = i + 1 == box.lines.size() || box.lines[i + 1].from > line.to;
        if (at >= line.from && (at < line.to || (at == line.to && (last || box.lines[i + 1].from != at))))
            return &line;
    }
    return nullptr;
}

std::size_t Browser::Impl::field_line_move(Tab& tab, dom::Element const& control, std::size_t at, bool up)
{
    std::u32string const text = field_text(tab, control);
    for (int attempt = 0; attempt < 2; ++attempt) {
        std::optional<FieldBox> const box = field_box(tab, control);
        if (!box)
            return at;
        layout::Fragment::ControlBox const& c = *box->fragment->control;
        layout::Fragment::ControlBox::TextLine const* const line = line_holding(c, at);
        if (!line)
            return at;
        std::size_t const index = static_cast<std::size_t>(line - c.lines.data());
        layout::ControlState& state = state_of(tab, control);
        float const x = state.goal_x ? *state.goal_x : line->stops[std::min(at - line->from, line->stops.size() - 1)];
        state.goal_x = x;
        if (up && index > 0)
            return nearest_stop(c.lines[index - 1], x);
        if (!up && index + 1 < c.lines.size())
            return nearest_stop(c.lines[index + 1], x);
        // The line beyond is out of view, or there is none.
        std::size_t const first = state.first_shown;
        if (up && first == 0)
            return 0;
        if (!up && first + c.lines.size() >= c.line_count)
            return text.size();
        state.first_shown = up ? first - 1 : first + 1;
        relayout(tab);
    }
    return at;
}

std::size_t Browser::Impl::field_line_edge(Tab& tab, dom::Element const& control, std::size_t at, bool end)
{
    if (std::optional<FieldBox> const box = field_box(tab, control)) {
        if (layout::Fragment::ControlBox::TextLine const* const line = line_holding(*box->fragment->control, at))
            return end ? line->to : line->from;
    }
    std::pair<std::size_t, std::size_t> const hard = field_edit::line_at(field_text(tab, control), at);
    return end ? hard.second : hard.first;
}

bool Browser::Impl::field_key(Tab& tab, dom::Element const& control, KeyEvent const& key)
{
    using layout::ControlKind;
    ControlKind const kind = layout::control_kind(control);
    if (!layout::is_text_kind(kind) || key.alt)
        return false;
    bool const textarea = kind == ControlKind::TextArea;
    std::u32string const text = field_text(tab, control);
    dom::forms::TextSelection const selection = field_selection(tab, control);
    std::size_t const focus = selection.focus();
    // A password's words are not shown: a word move goes to its ends.
    bool const words = key.ctrl && kind != ControlKind::Password;
    auto const move = [&](std::size_t to, bool keep_goal = false) {
        set_field_selection(tab, control, field_edit::moved(selection, to, key.shift), true, keep_goal);
        return true;
    };
    if (key.ctrl && key.key == Key::Letter) {
        switch (key.letter) {
        case U'A': select_all_in_control(tab); return true;
        case U'Z': field_history(tab, control, !key.shift); return true;
        case U'Y': field_history(tab, control, false); return true;
        default: return false;
        }
    }
    switch (key.key) {
    case Key::Left:
        if (!key.shift && !selection.collapsed())
            return move(selection.start);
        return move(words ? field_edit::previous_word_start(text, focus)
                : key.ctrl ? 0
                           : field_edit::previous_character(text, focus));
    case Key::Right:
        if (!key.shift && !selection.collapsed())
            return move(selection.end);
        return move(words ? field_edit::next_word_end(text, focus)
                : key.ctrl ? text.size()
                           : field_edit::next_character(text, focus));
    case Key::Home: return move(key.ctrl || !textarea ? 0 : field_line_edge(tab, control, focus, false));
    case Key::End: return move(key.ctrl || !textarea ? text.size() : field_line_edge(tab, control, focus, true));
    case Key::Up:
    case Key::Down:
        if (!textarea)
            return move(key.key == Key::Up ? 0 : text.size());
        return move(field_line_move(tab, control, focus, key.key == Key::Up), true);
    case Key::Backspace: {
        if (!selection.collapsed()) {
            field_edit(tab, control, "deleteContentBackward", selection.start, selection.end, {});
            return true;
        }
        std::size_t const from = words ? field_edit::previous_word_start(text, focus) : key.ctrl ? 0 : field_edit::previous_character(text, focus);
        field_edit(tab, control, words || key.ctrl ? "deleteWordBackward" : "deleteContentBackward", from, focus, {});
        return true;
    }
    case Key::Delete: {
        if (!selection.collapsed()) {
            field_edit(tab, control, "deleteContentForward", selection.start, selection.end, {});
            return true;
        }
        std::size_t const to = words ? field_edit::next_word_end(text, focus) : key.ctrl ? text.size() : field_edit::next_character(text, focus);
        field_edit(tab, control, words || key.ctrl ? "deleteWordForward" : "deleteContentForward", focus, to, {});
        return true;
    }
    case Key::Enter:
        if (!textarea) {
            // Enter commits what was typed, then the form's implicit
            // submission follows.
            commit_text_change(tab);
            return false;
        }
        field_edit(tab, control, "insertLineBreak", selection.start, selection.end, U"\n");
        return true;
    default: return false;
    }
}

bool Browser::Impl::field_insert(Tab& tab, dom::Element const& control, std::u32string text, std::string_view input_type)
{
    if (layout::control_kind(control) != layout::ControlKind::TextArea) {
        std::u32string flat;
        for (std::size_t i = 0; i < text.size(); ++i) {
            if (text[i] == U'\r' && i + 1 < text.size() && text[i + 1] == U'\n')
                continue;
            flat += text[i] == U'\n' || text[i] == U'\r' ? U' ' : text[i];
        }
        text = std::move(flat);
    } else {
        std::erase(text, U'\r');
    }
    dom::forms::TextSelection const selection = field_selection(tab, control);
    return field_edit(tab, control, input_type, selection.start, selection.end, std::move(text));
}

std::optional<std::string> Browser::Impl::selected_in_control(Tab& tab)
{
    if (!tab.controls.focused)
        return std::nullopt;
    dom::Element const& control = *tab.controls.focused;
    layout::ControlKind const kind = layout::control_kind(control);
    if (!layout::is_text_kind(kind) || kind == layout::ControlKind::Password)
        return std::nullopt;
    dom::forms::TextSelection const selection = field_selection(tab, control);
    if (selection.collapsed())
        return std::nullopt;
    std::u32string const text = field_text(tab, control);
    return utf8_of(text.substr(selection.start, selection.end - selection.start));
}

void Browser::Impl::cut_in_control()
{
    Tab* const tab = tab_with_focused_control();
    if (!tab || tab->controls.focused->has_attribute("readonly"))
        return;
    if (page_took_clipboard(*tab, "cut"))
        return;
    std::optional<std::string> const value = selected_in_control(*tab);
    if (!value || value->empty())
        return;
    write_clipboard(*value);
    dom::Element const& control = *tab->controls.focused;
    dom::forms::TextSelection const selection = field_selection(*tab, control);
    field_edit(*tab, control, "deleteByCut", selection.start, selection.end, {});
}

bool Browser::Impl::press_in_text_control(Tab& tab, int x, int y, bool shift)
{
    dom::Element const* const control = control_at(x, y);
    if (!control || !layout::is_text_kind(layout::control_kind(*control)) || control->has_attribute("disabled"))
        return false;
    auto const now = std::chrono::steady_clock::now();
    int const slop = static_cast<int>(std::lround(4 * scale));
    bool const again = field_press && field_press->control == control && now - field_press->at < std::chrono::milliseconds(500)
        && std::abs(x - field_press->x) <= slop && std::abs(y - field_press->y) <= slop;
    int const count = again ? std::min(field_press->count + 1, 3) : 1;
    field_press = FieldPress { control, now, x, y, count };
    if (tab.controls.focused != control) {
        focus_control(tab, control, false);
        spell_check_control(tab, *control);
        relayout(tab);
    }
    std::u32string const text = field_text(tab, *control);
    std::size_t const at = field_index_at(tab, *control, x, y).value_or(text.size());
    bool const password = layout::control_kind(*control) == layout::ControlKind::Password;
    std::pair<std::size_t, std::size_t> unit { at, at };
    if (count == 2)
        unit = password ? std::make_pair(std::size_t { 0 }, text.size()) : field_edit::word_at(text, at);
    else if (count == 3)
        unit = layout::control_kind(*control) == layout::ControlKind::TextArea ? field_edit::line_at(text, at)
                                                                               : std::make_pair(std::size_t { 0 }, text.size());
    dom::forms::TextSelection selection;
    if (shift && count == 1) {
        selection = field_edit::moved(field_selection(tab, *control), at, true);
    } else {
        selection.start = unit.first;
        selection.end = unit.second;
    }
    field_drag = FieldDrag { control, unit.first, unit.second, count, shift ? field_selection(tab, *control).anchor() : unit.first };
    if (shift && count == 1)
        field_drag->anchor = selection.anchor();
    set_field_selection(tab, *control, selection, false);
    return true;
}

void Browser::Impl::drag_in_text_control(Tab& tab, int x, int y)
{
    dom::Element const& control = *field_drag->control;
    if (tab.controls.focused != &control)
        return;
    std::optional<std::size_t> const at = field_index_at(tab, control, x, y);
    if (!at)
        return;
    std::u32string const text = field_text(tab, control);
    std::size_t to = *at;
    std::size_t anchor = field_drag->anchor;
    if (field_drag->count >= 2) {
        std::pair<std::size_t, std::size_t> const unit = field_drag->count == 2 ? field_edit::word_at(text, *at) : field_edit::line_at(text, *at);
        if (*at < field_drag->start) {
            to = unit.first;
            anchor = field_drag->end;
        } else {
            to = std::max(unit.second, field_drag->end);
            anchor = field_drag->start;
        }
    }
    dom::forms::TextSelection selection;
    selection.start = std::min(anchor, to);
    selection.end = std::max(anchor, to);
    selection.direction = to < anchor ? dom::forms::TextSelection::Direction::Backward : dom::forms::TextSelection::Direction::Forward;
    set_field_selection(tab, control, selection, false);
}

void Browser::Impl::end_text_control_drag(Tab& tab)
{
    dom::Element const* const control = field_drag->control;
    field_drag.reset();
    if (tab.controls.focused != control || !tab.realm)
        return;
    if (!field_selection(tab, *control).collapsed()) {
        script_started = std::chrono::steady_clock::now();
        realm_for(tab, *control)->text_control_selection_changed(const_cast<dom::Element&>(*control), true);
    }
}

void Browser::Impl::blur_control()
{
    Tab* const tab = active_tab();
    if (!tab || !tab->controls.focused)
        return;
    focus_control(*tab, nullptr, false);
    relayout(*tab);
    dirty.mark();
}

void Browser::Impl::submit_from(Tab& tab, dom::Element const& field)
{
    bindings::Realm* const realm = realm_for(tab, field);
    if (!realm)
        return;
    commit_text_change(tab); // change comes before what Enter sets off
    clicked_link.reset();
    script_started = std::chrono::steady_clock::now();
    if (tab.document && holds_control(tab, &field))
        realm->implicit_submission(const_cast<dom::Element&>(field));
    ensure_fresh(tab);
    dirty.mark();
    follow_clicked_link();
}

void Browser::Impl::fire_input_and_change(Tab& tab, dom::Element const& control)
{
    bindings::Realm* const realm = realm_for(tab, control);
    if (!realm)
        return;
    auto* const target = const_cast<dom::Element*>(&control);
    realm->reader_acted();
    realm->dispatch_event(target, "input", bindings::Realm::EventInit { true, false, true });
    realm->dispatch_event(target, "change", bindings::Realm::EventInit { true, false, false });
    ensure_fresh(tab);
}

css::ComputedStyle const* Browser::Impl::style_in_tab(Tab& tab, dom::Element const& element)
{
    css::StyleMap const* styles = &tab.styles;
    if (&element.document() != tab.document.get()) {
        FrameView* const view = view_of(tab, frame_holding_in(tab.frames, element.document()));
        if (!view)
            return nullptr;
        styles = &view->styles;
    }
    auto const it = styles->find(&element);
    return it == styles->end() ? nullptr : &it->second;
}

void Browser::Impl::collect_scrollable(layout::Fragment const& fragment, std::unordered_set<dom::Element const*>& out)
{
    if (fragment.element && fragment.style && !fragment.element->is_html("html") && !fragment.element->is_html("body")) {
        css::ComputedStyle const& s = *fragment.style;
        auto const reachable = [](css::Overflow overflow) {
            return overflow == css::Overflow::Auto || overflow == css::Overflow::Scroll;
        };
        if ((fragment.scroll_extent_y() > 0 && reachable(s.overflow_y)) || (fragment.scroll_extent_x() > 0 && reachable(s.overflow_x)))
            out.insert(fragment.element);
    }
    for (layout::Fragment const& child : fragment.children)
        collect_scrollable(child, out);
}

void Browser::Impl::collect_scrollable_frames(DrawnFrames const& frames, std::unordered_set<dom::Element const*>& out)
{
    for (auto const& [element, drawn] : frames) {
        if (!drawn.view)
            continue;
        collect_scrollable(drawn.view->layout.root, out);
        collect_scrollable_frames(drawn.view->frames, out);
    }
}

dom::focus::Environment Browser::Impl::focus_environment(Tab& tab)
{
    ensure_fresh(tab);
    auto scrollable = std::make_shared<std::unordered_set<dom::Element const*>>();
    collect_scrollable(tab.layout.root, *scrollable);
    collect_scrollable_frames(tab.frames, *scrollable);
    dom::focus::Environment env;
    env.facts = [this, &tab, scrollable](dom::Element const& element) {
        dom::focus::ElementFacts facts;
        css::ComputedStyle const* const style = style_in_tab(tab, element);
        if (!style) {
            // Never styled: in no document of the tab that is drawn.
            facts.display_none = true;
            return facts;
        }
        facts.display_none = style->display == css::Display::None;
        facts.display_contents = style->display == css::Display::Contents;
        facts.visible = style->visibility == css::Visibility::Visible;
        facts.inert = style->inert;
        facts.scrollable = scrollable->contains(&element);
        // A document in design mode: its realm says its body is the host.
        if (element.is_html("body") || element.is_html("html")) {
            if (bindings::Realm* const realm = realm_for(tab, element))
                facts.editing_host = realm->editing_host(const_cast<dom::Element&>(element)) == &element;
        }
        return facts;
    };
    env.content_document = [&tab](dom::Element const& container) -> dom::Document const* {
        FrameView const* const view = view_of(tab, &container);
        return view ? view->document : nullptr;
    };
    env.container_of = [&tab](dom::Document const& document) { return frame_holding_in(tab.frames, document); };
    return env;
}

bool Browser::Impl::tab_holds_node(Tab const& tab, dom::Node const* wanted)
{
    auto const in = [wanted](dom::Node const& root) {
        bool found = false;
        dom::for_each_shadow_including(root, [&](dom::Node const& node) {
            if (&node == wanted)
                found = true;
        });
        return found;
    };
    if (!wanted || !tab.document)
        return false;
    if (in(*tab.document))
        return true;
    auto const in_frames = [&](auto const& self, DrawnFrames const& frames) -> bool {
        for (auto const& [element, drawn] : frames) {
            if (drawn.view && drawn.view->document && (in(*drawn.view->document) || self(self, drawn.view->frames)))
                return true;
        }
        return false;
    };
    return in_frames(in_frames, tab.frames);
}

void Browser::Impl::forget_page(Tab& tab)
{
    tab.focus_start = nullptr;
    tab.focus_frame = nullptr;
    tab.scroller_frame = nullptr;
    tab.editor_misspelled.clear();
    tab.editor_spelled_host = nullptr;
    tab.selection.reset();
    tab.selection_frame = nullptr;
    tab.selection_view.reset();
}

void Browser::Impl::forget_documents(Tab& tab, dom::Element const& container, std::vector<dom::Document const*> const& gone)
{
    auto const closing = [&gone](dom::Document const* document) {
        return std::find(gone.begin(), gone.end(), document) != gone.end();
    };
    auto const going = [&closing](dom::Node const* node) { return node && closing(&node->document()); };
    if (going(tab.focus_start))
        tab.focus_start = nullptr;
    if (going(tab.controls.focused)) {
        for (dom::Element const* at = frame_holding_in(tab.frames, tab.controls.focused->document()); at;
             at = frame_holding_in(tab.frames, at->document())) {
            if (!going(at))
                at->document().set_focused(nullptr, false);
        }
        tab.controls.focused = nullptr;
        if (!going(&container))
            tab.focus_start = &container;
    }
    if (going(tab.controls.edited)) {
        tab.controls.edited = nullptr;
        tab.controls.value_before_edits.clear();
    }
    if (going(tab.controls.preedit_owner)) {
        tab.controls.preedit_owner = nullptr;
        tab.controls.preedit.clear();
    }
    std::erase_if(tab.controls.states, [&going](auto const& entry) { return going(entry.first); });
    if (going(tab.scroller))
        tab.scroller = nullptr;
    if (going(tab.inspected))
        tab.inspected = nullptr;
    if (going(devtools.pointed))
        devtools.pointed = nullptr;
    if (going(tab.focus_frame))
        tab.focus_frame = nullptr;
    if (going(tab.scroller_frame))
        tab.scroller_frame = nullptr;
    if (going(tab.editor_spelled_host)) {
        tab.editor_misspelled.clear();
        tab.editor_spelled_host = nullptr;
    }
    // A selection in a frame indexes its view's runs.
    if (tab.selection_frame) {
        std::shared_ptr<FrameView> const view = tab.selection_view.lock();
        if (going(tab.selection_frame) || (view && closing(view->document))) {
            tab.selection.reset();
            tab.selection_frame = nullptr;
            tab.selection_view.reset();
            selecting = false;
            dirty.mark();
        }
    }
    auto const detach = [&](auto const& self, DrawnFrames& frames) -> void {
        for (auto& [element, drawn] : frames) {
            if (!drawn.view)
                continue;
            if (closing(drawn.view->document)) {
                tab.closed_views.push_back(std::move(drawn.view));
                drawn.view.reset();
                drawn.stale = true;
            } else {
                self(self, drawn.view->frames);
            }
        }
    };
    detach(detach, tab.frames);
}

dom::Node const* Browser::Impl::focus_origin(Tab& tab)
{
    if (tab.focus_start && !tab_holds_node(tab, tab.focus_start))
        tab.focus_start = nullptr;
    return tab.focus_start ? tab.focus_start : tab.controls.focused;
}

void Browser::Impl::sequential_focus(Tab& tab, bool backward)
{
    if (!tab.document) {
        leave_page(tab, backward);
        return;
    }
    dom::focus::Environment const env = focus_environment(tab);
    dom::Element const* const next = dom::focus::sequential_next(*tab.document, focus_origin(tab), backward, env);
    if (!next) {
        leave_page(tab, backward);
        return;
    }
    focus_by_keyboard(tab, *next);
}

void Browser::Impl::focus_by_keyboard(Tab& tab, dom::Element const& element)
{
    tab.focus_start = nullptr;
    focus_control(tab, &element, true);
    if (tab.controls.focused != &element)
        return; // a listener moved the focus on
    if (layout::is_control(element) && layout::is_text_kind(layout::control_kind(element))) {
        spell_check_control(tab, element);
        select_all_in_control(tab);
    }
    relayout(tab);
    reveal_element(tab, element);
    dirty.mark();
}

void Browser::Impl::reveal_element(Tab& tab, dom::Element const& element)
{
    dom::Element const* const container = frame_holding_in(tab.frames, element.document());
    std::vector<FrameStep> const chain = frames_to(tab, container);
    if (container && chain.empty())
        return;
    layout::Fragment const& root = chain.empty() ? tab.layout.root : chain.back().view->layout.root;
    layout::Fragment const* const box = fragment_for(root, &element);
    if (!box)
        return;
    if (chain.empty()) {
        std::vector<layout::Fragment const*> scrollers;
        if (scroll_chain(tab.layout.root, box, nullptr, scrollers) && !scrollers.empty()) {
            reveal_within_boxes(tab, scrollers, [box] {
                return Rect { static_cast<int>(box->x), static_cast<int>(box->y), static_cast<int>(box->width) + 1,
                    static_cast<int>(box->height) + 1 };
            });
        }
    }
    // Down the frame, then the frame's box on the page.
    float top = box->y;
    float bottom = box->y + box->height;
    if (!chain.empty()) {
        FrameView& view = *chain.back().view;
        int want = view.scroll_y;
        if (top < static_cast<float>(want))
            want = static_cast<int>(top);
        else if (bottom > static_cast<float>(want + view.height))
            want = static_cast<int>(std::ceil(bottom)) - view.height;
        scroll_frame_to(tab, chain, want);
        auto const [ox, oy] = origin_of(chain);
        top = box->y + oy;
        bottom = box->y + box->height + oy;
    }
    int const viewport = layout_chrome().content.height;
    if (top < static_cast<float>(tab.scroll_y))
        set_scroll(tab, static_cast<int>(top));
    else if (bottom > static_cast<float>(tab.scroll_y + viewport))
        set_scroll(tab, std::min(static_cast<int>(top), static_cast<int>(std::ceil(bottom)) - viewport));
}

void Browser::Impl::leave_page(Tab& tab, bool backward)
{
    if (tab.controls.focused)
        focus_control(tab, nullptr, false);
    tab.focus_start = nullptr;
    relayout(tab);
    dirty.mark();
    if (engine_self) {
        ask_shell(asks::FocusToolbar { backward });
        return;
    }
    focus_chrome_edge(backward);
}

void Browser::Impl::enter_page_focus(bool backward)
{
    Tab* const tab = active_tab();
    if (!tab || !tab->document)
        return;
    tab->focus_start = nullptr;
    dom::focus::Environment const env = focus_environment(*tab);
    if (dom::Element const* const first = dom::focus::sequential_next(*tab->document, nullptr, backward, env))
        focus_by_keyboard(*tab, *first);
    dirty.mark();
}

std::vector<Browser::Impl::ChromeStop> Browser::Impl::chrome_stops()
{
    Tab const* const tab = active_tab();
    std::vector<ChromeStop> stops;
    if (can_go(-1))
        stops.push_back(ChromeStop::Back);
    if (can_go(+1))
        stops.push_back(ChromeStop::Forward);
    if (tab && tab->current())
        stops.push_back(ChromeStop::Reload);
    if (home_button_shown)
        stops.push_back(ChromeStop::Home);
    stops.push_back(ChromeStop::Address);
    if (can_bookmark_page())
        stops.push_back(ChromeStop::Star);
    if (reader_available())
        stops.push_back(ChromeStop::Reader);
    stops.push_back(ChromeStop::Menu);
    return stops;
}

void Browser::Impl::set_chrome_stop(ChromeStop stop)
{
    question_focus.reset();
    find_focus = false;
    if (stop == ChromeStop::Address) {
        chrome_focus.reset();
        focus_address(true);
    } else {
        blur_address();
        chrome_focus = stop;
    }
    dirty.mark();
}

void Browser::Impl::focus_chrome_edge(bool backward)
{
    std::vector<ChromeStop> const stops = chrome_stops();
    set_chrome_stop(backward ? stops.back() : stops.front());
}

void Browser::Impl::chrome_tab(bool backward)
{
    std::vector<ChromeStop> const stops = chrome_stops();
    std::optional<ChromeStop> const at = address_focus ? std::optional<ChromeStop>(ChromeStop::Address) : chrome_focus;
    auto const it = at ? std::find(stops.begin(), stops.end(), *at) : stops.end();
    if (it == stops.end()) {
        focus_chrome_edge(backward);
        return;
    }
    std::size_t const index = static_cast<std::size_t>(it - stops.begin());
    if (backward ? index == 0 : index + 1 == stops.size()) {
        chrome_focus.reset();
        blur_address();
        if (pages_in_engines)
            tell_front(news::FocusEntered { backward });
        else
            enter_page_focus(backward);
        dirty.mark();
        return;
    }
    set_chrome_stop(stops[backward ? index - 1 : index + 1]);
}

bool Browser::Impl::chrome_key(KeyEvent const& key)
{
    if (!chrome_focus || key.ctrl || key.alt)
        return false;
    ChromeStop const stop = *chrome_focus;
    switch (key.key) {
    case Key::Tab: chrome_tab(key.shift); return true;
    case Key::Left:
    case Key::Right: {
        std::vector<ChromeStop> const stops = chrome_stops();
        auto const it = std::find(stops.begin(), stops.end(), stop);
        if (it == stops.end())
            return true;
        std::size_t const index = static_cast<std::size_t>(it - stops.begin());
        if (key.key == Key::Left && index > 0)
            set_chrome_stop(stops[index - 1]);
        else if (key.key == Key::Right && index + 1 < stops.size())
            set_chrome_stop(stops[index + 1]);
        return true;
    }
    case Key::Escape:
        chrome_focus.reset();
        dirty.mark();
        return true;
    case Key::Enter:
    case Key::Space:
        switch (stop) {
        case ChromeStop::Back: go(-1); break;
        case ChromeStop::Forward: go(+1); break;
        case ChromeStop::Reload: reload_or_stop(); break;
        case ChromeStop::Home: go_home(); break;
        case ChromeStop::Star: bookmark_page(); break;
        case ChromeStop::Reader: toggle_reader(); break;
        case ChromeStop::Menu: open_main_menu(); break;
        case ChromeStop::Address: break;
        }
        // A button whose press leaves it with nothing to do (back at
        // the first page) lets go of the keyboard to its neighbor.
        if (chrome_focus) {
            std::vector<ChromeStop> const stops = chrome_stops();
            if (std::find(stops.begin(), stops.end(), *chrome_focus) == stops.end())
                focus_chrome_edge(false);
        }
        dirty.mark();
        return true;
    default: return true; // the toolbar's keys are its own
    }
}

Rect Browser::Impl::chrome_stop_rect(ChromeLayout const& c, ChromeStop stop) const
{
    switch (stop) {
    case ChromeStop::Back: return c.back_button;
    case ChromeStop::Forward: return c.forward_button;
    case ChromeStop::Reload: return c.reload_button;
    case ChromeStop::Home: return c.home_button;
    case ChromeStop::Address: return c.address;
    case ChromeStop::Star: return c.star_button;
    case ChromeStop::Reader: return c.reader_button;
    case ChromeStop::Menu: return c.menu_button;
    }
    return {};
}

void Browser::Impl::press_focus(int x, int y)
{
    Tab* const tab = active_tab();
    if (!tab || !tab->document)
        return;
    std::optional<std::pair<float, float>> const point = page_point(x, y);
    std::vector<FrameStep> const chain = point ? frames_at(*tab, point->first, point->second) : std::vector<FrameStep> {};
    dom::Element const* const target = !point ? nullptr
        : chain.empty() ? target_at(tab->layout.root, point->first, point->second, tab->styles)
                        : target_at(chain.back().view->layout.root, chain.back().x, chain.back().y, chain.back().view->styles);
    dom::Element const* focus_to = nullptr;
    if (target) {
        dom::focus::Environment const env = focus_environment(*tab);
        focus_to = dom::focus::click_focus_target(*target, env);
        // Inside a host that delegates the focus, a press on what takes
        // none leaves it where it is in that tree.
        if (focus_to && tab->controls.focused && focus_to != tab->controls.focused) {
            for (dom::Node const* at = target; at; at = dom::flat_parent(*at)) {
                if (!at->is_element())
                    continue;
                dom::ShadowRoot const* const shadow = static_cast<dom::Element const*>(at)->shadow_root();
                if (shadow && shadow->delegates_focus && &tab->controls.focused->root() == shadow) {
                    focus_to = tab->controls.focused;
                    break;
                }
            }
        }
    }
    if (!focus_to) {
        blur_control();
        tab->focus_start = target;
        return;
    }
    tab->focus_start = nullptr;
    if (focus_to != tab->controls.focused) {
        focus_control(*tab, focus_to, false);
        relayout(*tab);
    }
    dirty.mark();
}

void Browser::Impl::keyboard_activate(Tab& tab, dom::Element const& element, KeyEvent const& key)
{
    bindings::Realm* const realm = realm_for(tab, element);
    if (!realm)
        return;
    script_started = std::chrono::steady_clock::now();
    auto& target = const_cast<dom::Element&>(element);
    clicked_link.reset();
    realm->keyboard_click(target, key_init_for(key));
    ensure_fresh(tab);
    relayout(tab);
    dirty.mark();
    follow_clicked_link();
}

bool Browser::Impl::focused_element_key(Tab& tab, KeyEvent const& key)
{
    dom::Element const* const focused = tab.controls.focused;
    if (!focused || layout::is_control(*focused) || key.alt || (key.key != Key::Enter && key.key != Key::Space))
        return false;
    if (!bindings::keyboard_activates(*focused, key.key == Key::Enter ? "Enter" : " "))
        return false;
    keyboard_activate(tab, *focused, key);
    return true;
}

void Browser::Impl::scroll_where_focused(Tab& tab)
{
    dom::Element const* const focused = tab.controls.focused;
    if (!focused || &focused->document() != tab.document.get())
        return;
    std::unordered_set<dom::Element const*> scrollable;
    collect_scrollable(tab.layout.root, scrollable);
    for (dom::Node const* at = focused; at; at = dom::flat_parent(*at)) {
        if (at->is_element() && scrollable.contains(static_cast<dom::Element const*>(at))) {
            tab.scroller = static_cast<dom::Element const*>(at);
            tab.scroller_frame = nullptr;
            return;
        }
    }
}

bool Browser::Impl::edit_control(KeyEvent const& key)
{
    Tab* const tab = tab_with_focused_control();
    if (!tab)
        return false;
    using layout::ControlKind;
    dom::Element const& control = *tab->controls.focused;
    // A link, an element with a tabindex, a frame: no control's keys.
    if (!layout::is_control(control))
        return false;
    ControlKind const kind = layout::control_kind(control);
    bool changed = true;
    if (key.key == Key::Escape) {
        focus_control(*tab, nullptr, false);
    } else if (layout::is_text_kind(kind)) {
        if (key.key == Key::Enter && kind != ControlKind::TextArea) {
            submit_from(*tab, control);
            return true;
        }
        if ((key.key == Key::Up || key.key == Key::Down) && !key.alt && !key.ctrl && dom::forms::input_type(control) == "number") {
            spin(*tab, control, key.key == Key::Up);
            return true;
        }
        field_key(*tab, control, key);
        return true; // a focused field keeps every key from the page
    } else {
        switch (kind) {
        case ControlKind::Checkbox:
        case ControlKind::Radio:
        {
            // Space: as a click, with all that a click on the box does.
            auto const click_box = [&](dom::Element const& box) {
                if (bindings::Realm* const realm = realm_for(*tab, box))
                    realm->keyboard_click(const_cast<dom::Element&>(box), {});
            };
            bool const arrow = key.key == Key::Left || key.key == Key::Right || key.key == Key::Up || key.key == Key::Down;
            if (key.key == Key::Space) {
                click_box(control);
            } else if (kind == ControlKind::Radio && arrow && !key.ctrl && !key.alt) {
                // The arrows move along the radio group, round at its
                // ends, focusing and checking the button they come to —
                // with its click, as every engine does (HTML §4.10.5.1.15).
                dom::focus::Environment const env = focus_environment(*tab);
                std::vector<dom::Element const*> group;
                dom::forms::each_in_radio_group(control, [&](dom::Element const& member) {
                    if (&member == &control || dom::focus::is_focusable_area(member, env))
                        group.push_back(&member);
                });
                auto const at = std::find(group.begin(), group.end(), &control);
                if (group.size() > 1 && at != group.end()) {
                    std::size_t const index = static_cast<std::size_t>(at - group.begin());
                    bool const back = key.key == Key::Left || key.key == Key::Up;
                    dom::Element const& next = *group[back ? (index + group.size() - 1) % group.size() : (index + 1) % group.size()];
                    focus_by_keyboard(*tab, next);
                    if (tab->controls.focused == &next)
                        click_box(next);
                }
            } else {
                changed = false;
            }
            break;
        }
        case ControlKind::Submit:
        case ControlKind::Button:
            // Enter and Space press the button: its click, then what it
            // does (a submission, a reset) unless the page canceled it.
            if ((key.key == Key::Space || key.key == Key::Enter) && !key.alt) {
                keyboard_activate(*tab, control, key);
                return true;
            }
            changed = false;
            break;
        case ControlKind::File:
        case ControlKind::Color:
            if (key.key == Key::Space || key.key == Key::Enter) {
                show_picker(*tab, control);
                return true;
            }
            changed = false;
            break;
        case ControlKind::Range:
            return slider_key(*tab, control, key);
        case ControlKind::Date:
            return date_key(*tab, control, key);
        case ControlKind::Select:
            return select_key(*tab, control, key);
        default:
            changed = false;
            break;
        }
    }
    if (!changed)
        return false;
    relayout(*tab);
    dirty.mark();
    return true;
}

bool Browser::Impl::choose_in_select(Tab& tab, dom::Element const& select, std::vector<dom::Element const*> const& chosen)
{
    if (layout::selected_options(select, &tab.controls) == chosen)
        return false;
    for (auto const& [element, selected] : dom::forms::choose_options(select, chosen, layout::live_choice(&tab.controls))) {
        state_of(tab, *element).checked = selected;
        restyle_control(*element);
    }
    restyle_control(select);
    relayout(tab);
    dirty.mark();
    fire_input_and_change(tab, select);
    return true;
}

std::u32string Browser::Impl::lowered(std::u32string text)
{
    for (char32_t& c : text)
        c = to_lowercase(c);
    return text;
}

std::optional<std::size_t> Browser::Impl::find_as_typed(char32_t code_point, std::vector<std::string> const& labels, std::optional<std::size_t> from)
{
    double const now = script_now();
    if (now - typed_ahead_at > 1000)
        typed_ahead.clear();
    if (labels.empty() || code_point < 0x20 || (code_point == U' ' && typed_ahead.empty()))
        return std::nullopt;
    typed_ahead_at = now;
    typed_ahead += code_point;
    bool const repeated = std::all_of(typed_ahead.begin(), typed_ahead.end(), [&](char32_t c) { return c == typed_ahead.front(); });
    std::u32string const wanted = lowered(repeated ? typed_ahead.substr(0, 1) : typed_ahead);
    std::size_t const start = from.value_or(labels.size() - 1) + (repeated ? 1 : 0);
    for (std::size_t i = 0; i < labels.size(); ++i) {
        std::size_t const at = (start + i) % labels.size();
        if (lowered(decode_utf8(labels[at])).starts_with(wanted))
            return at;
    }
    return std::nullopt;
}

std::pair<layout::Fragment const*, std::pair<float, float>> Browser::Impl::control_fragment(Tab& tab, dom::Element const& control) const
{
    std::vector<FrameStep> const chain = frames_to(tab, frame_holding_in(tab.frames, control.document()));
    layout::Fragment const& root = chain.empty() ? tab.layout.root : chain.back().view->layout.root;
    layout::Fragment const* const box = fragment_for(root, &control);
    return { box && box->control ? box : nullptr, origin_of(chain) };
}

std::optional<Rect> Browser::Impl::control_rect(Tab& tab, dom::Element const& control) const
{
    auto const [box, origin] = control_fragment(tab, control);
    if (!box)
        return std::nullopt;
    ChromeLayout const c = layout_chrome();
    return Rect { c.content.x + static_cast<int>(std::lround(box->control->x + origin.first)),
        c.content.y + static_cast<int>(std::lround(box->control->y + origin.second)) - tab.scroll_y,
        static_cast<int>(std::lround(box->control->width)), static_cast<int>(std::lround(box->control->height)) };
}

std::vector<layout::SelectRow> Browser::Impl::rows_of(Tab& tab, dom::Element const& select)
{
    std::vector<FrameStep> const chain = frames_to(tab, frame_holding_in(tab.frames, select.document()));
    css::StyleMap const& styles = chain.empty() ? tab.styles : chain.back().view->styles;
    return layout::select_rows(select, &tab.controls, [&styles](dom::Element const& row) {
        auto const own = styles.find(&row);
        return own == styles.end() || own->second.display != css::Display::None;
    });
}

dom::Element const* Browser::Impl::option_at(Tab& tab, dom::Element const& select, int y) const
{
    auto const [box, origin] = control_fragment(tab, select);
    if (!box)
        return nullptr;
    float const at = static_cast<float>(y - layout_chrome().content.y + tab.scroll_y) - origin.second;
    std::vector<layout::SelectRow> const rows = rows_of(tab, select);
    dom::Element const* nearest = nullptr;
    float distance = 0;
    for (layout::Fragment::ControlBox::TextLine const& line : box->control->lines) {
        if (line.from >= rows.size() || !rows[line.from].option || rows[line.from].disabled)
            continue;
        float const away = at < line.top ? line.top - at : at >= line.bottom ? at - line.bottom + 1 : 0;
        if (!nearest || away < distance) {
            nearest = rows[line.from].option;
            distance = away;
        }
    }
    return nearest;
}

bool Browser::Impl::scroll_list_box(Tab& tab, dom::Element const& select, int rows)
{
    auto const [box, origin] = control_fragment(tab, select);
    if (!box || box->control->line_count <= box->control->rows_shown)
        return false;
    layout::ControlState& state = state_of(tab, select);
    auto const most = static_cast<std::ptrdiff_t>(box->control->line_count - box->control->rows_shown);
    auto const first = static_cast<std::ptrdiff_t>(box->control->first_row);
    auto const next = std::clamp(first + rows, std::ptrdiff_t { 0 }, most);
    state.first_shown = static_cast<std::size_t>(next);
    state.scrolled = true;
    if (next == first)
        return false;
    relayout(tab);
    dirty.mark();
    return true;
}

void Browser::Impl::show_in_list_box(Tab& tab, dom::Element const& select, dom::Element const& option)
{
    if (!dom::forms::is_list_box(select))
        return;
    ensure_fresh(tab);
    auto const [box, origin] = control_fragment(tab, select);
    if (!box)
        return;
    std::vector<layout::SelectRow> const rows = rows_of(tab, select);
    std::size_t row = 0;
    while (row < rows.size() && rows[row].option != &option)
        ++row;
    std::size_t const first = box->control->first_row;
    std::size_t const shown = std::max<std::size_t>(1, box->control->rows_shown);
    if (row >= rows.size() || (row >= first && row < first + shown))
        return;
    layout::ControlState& state = state_of(tab, select);
    state.first_shown = row < first ? row : row + 1 - shown;
    state.scrolled = true;
    relayout(tab);
    dirty.mark();
}

std::vector<dom::Element const*> Browser::Impl::options_between(std::vector<dom::Element const*> const& options, dom::Element const* from, dom::Element const* to)
{
    auto a = std::find(options.begin(), options.end(), from);
    auto b = std::find(options.begin(), options.end(), to);
    if (b == options.end())
        return {};
    if (a == options.end())
        a = b;
    if (b < a)
        std::swap(a, b);
    return { a, b + 1 };
}

void Browser::Impl::show_choice(Tab& tab, dom::Element const& select, std::vector<dom::Element const*> const& chosen)
{
    if (layout::selected_options(select, &tab.controls) == chosen)
        return;
    for (auto const& [element, selected] : dom::forms::choose_options(select, chosen, layout::live_choice(&tab.controls))) {
        state_of(tab, *element).checked = selected;
        restyle_control(*element);
    }
    restyle_control(select);
    relayout(tab);
    dirty.mark();
}

void Browser::Impl::press_in_list_box(Tab& tab, dom::Element const& select, int y, platform::Modifiers const& modifiers)
{
    dom::Element const* const option = option_at(tab, select, y);
    if (!option)
        return;
    bool const multiple = select.has_attribute("multiple");
    ListDrag drag;
    drag.select = &select;
    drag.before = layout::selected_options(select, &tab.controls);
    bool const was = std::find(drag.before.begin(), drag.before.end(), option) != drag.before.end();
    bool const known = list_anchor && dom::forms::select_of(*list_anchor) == &select;
    drag.anchor = multiple && modifiers.shift && known ? list_anchor : option;
    if (multiple && modifiers.ctrl) {
        drag.kept = drag.before;
        drag.choose = !was;
    }
    list_anchor = drag.anchor;
    list_drag = std::move(drag);
    drag_in_list_box(tab, y);
}

void Browser::Impl::drag_in_list_box(Tab& tab, int y)
{
    if (!list_drag || !list_drag->select->is_connected())
        return;
    dom::Element const& select = *list_drag->select;
    // Past its ends the list scrolls after the pointer.
    if (std::optional<Rect> const at = control_rect(tab, select)) {
        if (y < at->y)
            scroll_list_box(tab, select, -1);
        else if (y >= at->bottom())
            scroll_list_box(tab, select, 1);
    }
    dom::Element const* const option = option_at(tab, select, y);
    if (!option)
        return;
    list_cursor = option;
    if (!select.has_attribute("multiple")) {
        show_choice(tab, select, { option });
        return;
    }
    std::vector<dom::Element const*> const options = open_options(tab, select);
    std::vector<dom::Element const*> const over = options_between(options, list_drag->anchor, option);
    std::vector<dom::Element const*> chosen;
    for (dom::Element const* const one : dom::forms::select_options(select)) {
        bool const dragged = std::find(over.begin(), over.end(), one) != over.end();
        bool const kept = std::find(list_drag->kept.begin(), list_drag->kept.end(), one) != list_drag->kept.end();
        if (dragged ? list_drag->choose : kept)
            chosen.push_back(one);
    }
    show_choice(tab, select, chosen);
}

void Browser::Impl::end_list_drag(Tab& tab)
{
    std::optional<ListDrag> const drag = std::exchange(list_drag, std::nullopt);
    if (drag && drag->select->is_connected() && layout::selected_options(*drag->select, &tab.controls) != drag->before)
        fire_input_and_change(tab, *drag->select);
}

bool Browser::Impl::list_box_key(Tab& tab, dom::Element const& select, KeyEvent const& key)
{
    std::vector<dom::Element const*> const options = open_options(tab, select);
    if (options.empty())
        return false;
    bool const multiple = select.has_attribute("multiple");
    std::vector<dom::Element const*> const selected = layout::selected_options(select, &tab.controls);
    auto at = std::find(options.begin(), options.end(), list_cursor);
    if (at == options.end() || (!multiple && !selected.empty()))
        at = selected.empty() ? options.end() : std::find(options.begin(), options.end(), selected.front());
    std::ptrdiff_t const count = std::ssize(options);
    std::ptrdiff_t const now = at == options.end() ? -1 : at - options.begin();
    auto const [box, origin] = control_fragment(tab, select);
    std::ptrdiff_t const page = box ? std::max<std::ptrdiff_t>(1, static_cast<std::ptrdiff_t>(box->control->rows_shown) - 1) : 1;
    std::ptrdiff_t next = now;
    switch (key.key) {
    case Key::Down: next = now + 1; break;
    case Key::Up: next = now < 0 ? count - 1 : now - 1; break;
    case Key::PageDown: next = now + page; break;
    case Key::PageUp: next = now - page; break;
    case Key::Home: next = 0; break;
    case Key::End: next = count - 1; break;
    case Key::Space: {
        if (now < 0)
            return true;
        std::vector<dom::Element const*> chosen { options[static_cast<std::size_t>(now)] };
        if (multiple) {
            bool const was = std::find(selected.begin(), selected.end(), chosen.front()) != selected.end();
            std::vector<dom::Element const*> turned;
            for (dom::Element const* const one : dom::forms::select_options(select)) {
                bool const held = std::find(selected.begin(), selected.end(), one) != selected.end();
                if (one == chosen.front() ? !was : held)
                    turned.push_back(one);
            }
            chosen = std::move(turned);
        }
        choose_in_select(tab, select, chosen);
        return true;
    }
    default: return false;
    }
    dom::Element const* const to = options[static_cast<std::size_t>(std::clamp(next, std::ptrdiff_t { 0 }, count - 1))];
    bool const known = list_anchor && dom::forms::select_of(*list_anchor) == &select;
    list_cursor = to;
    if (multiple && key.shift) {
        if (!known)
            list_anchor = now < 0 ? to : options[static_cast<std::size_t>(now)];
        choose_in_select(tab, select, options_between(options, list_anchor, to));
    } else {
        list_anchor = to;
        choose_in_select(tab, select, { to });
    }
    show_in_list_box(tab, select, *to);
    return true;
}

bool Browser::Impl::press_in_control(Tab& tab, int x, int y, platform::Modifiers const& modifiers)
{
    dom::Element const* const control = control_at(x, y);
    if (!control || dom::forms::actually_disabled(*control))
        return false;
    // (A label's press is not its control's.)
    std::optional<Rect> const at = control_rect(tab, *control);
    if (!at || !at->contains(x, y))
        return false;
    switch (layout::control_kind(*control)) {
    case layout::ControlKind::Select:
        focus_control(tab, control, false);
        if (dom::forms::is_list_box(*control))
            press_in_list_box(tab, *control, y, modifiers);
        else
            open_select_list(tab, *control);
        return true;
    case layout::ControlKind::Range:
        focus_control(tab, control, false);
        press_slider(tab, *control, x, y);
        return true;
    case layout::ControlKind::Date:
        press_date(tab, *control, x, y);
        return true;
    default:
        return false;
    }
}

bool Browser::Impl::set_by_reader(Tab& tab, dom::Element const& control, std::string const& value, bool settled)
{
    std::string const type = dom::forms::input_type(control);
    std::string const made = dom::forms::sanitize_value(control, type, value);
    if (made == dom::forms::sanitize_value(control, type, layout::control_value(control, &tab.controls)))
        return false;
    state_of(tab, control).value = made;
    control.set_reader_input(dom::Element::ReaderInput::None);
    restyle_value(tab, control);
    relayout(tab);
    dirty.mark();
    tell_of_value(tab, control, true, settled);
    return true;
}

void Browser::Impl::tell_of_value(Tab& tab, dom::Element const& control, bool input, bool change)
{
    bindings::Realm* const realm = realm_for(tab, control);
    if (!realm)
        return;
    auto* const target = const_cast<dom::Element*>(&control);
    script_started = std::chrono::steady_clock::now();
    realm->reader_acted();
    if (input)
        realm->dispatch_event(target, "input", bindings::Realm::EventInit { true, false, true });
    if (change)
        realm->dispatch_event(target, "change", bindings::Realm::EventInit { true, false, false });
    ensure_fresh(tab);
}

std::optional<Browser::Impl::SliderPlace> Browser::Impl::slider_place(Tab& tab, dom::Element const& slider, int x, int y) const
{
    using Role = layout::Fragment::ControlBox::PartRole;
    auto const [box, origin] = control_fragment(tab, slider);
    if (!box || !box->control->part(Role::Thumb))
        return std::nullopt;
    layout::Fragment::ControlBox const& control = *box->control;
    layout::Fragment::ControlBox::Span const& thumb = control.part(Role::Thumb)->box;
    ChromeLayout const c = layout_chrome();
    float const px = static_cast<float>(x - c.content.x) - origin.first;
    float const py = static_cast<float>(y - c.content.y + tab.scroll_y) - origin.second;
    SliderPlace out;
    out.at = control.upright ? py : px;
    out.thumb = control.upright ? (thumb.top + thumb.bottom) / 2 : (thumb.x0 + thumb.x1) / 2;
    out.first = control.backwards ? control.lane.second : control.lane.first;
    out.last = control.backwards ? control.lane.first : control.lane.second;
    out.on_thumb = px >= thumb.x0 && px < thumb.x1 && py >= thumb.top && py < thumb.bottom;
    return out;
}

void Browser::Impl::move_slider(Tab& tab, dom::Element const& slider, SliderPlace const& place, float middle)
{
    dom::forms::NumberRange const range = dom::forms::range_of(slider);
    double const length = static_cast<double>(place.last) - static_cast<double>(place.first);
    if (length == 0 || range.max <= range.min)
        return;
    double const share = std::clamp((static_cast<double>(middle) - static_cast<double>(place.first)) / length, 0.0, 1.0);
    double number = range.min + share * (range.max - range.min);
    // A value its data list names draws the thumb to it.
    for (double const named : dom::forms::suggested_numbers(slider)) {
        if (named >= range.min && named <= range.max
            && std::abs((named - number) / (range.max - range.min) * length) < 5.0 * static_cast<double>(scale)) {
            number = named;
            break;
        }
    }
    set_by_reader(tab, slider, dom::forms::number_text(dom::forms::value_in_range(range, number)), false);
}

void Browser::Impl::press_slider(Tab& tab, dom::Element const& slider, int x, int y)
{
    ensure_fresh(tab);
    std::optional<SliderPlace> const place = slider_place(tab, slider, x, y);
    if (!place)
        return;
    slider_drag = SliderDrag { &slider, place->on_thumb ? place->at - place->thumb : 0,
        dom::forms::sanitize_value(slider, "range", layout::control_value(slider, &tab.controls)) };
    // On the thumb it is only taken hold of; anywhere else it comes there.
    if (!place->on_thumb)
        move_slider(tab, slider, *place, place->at);
}

void Browser::Impl::drag_slider(Tab& tab, int x, int y)
{
    dom::Element const* const slider = slider_drag->control;
    if (!holds_control(tab, slider) || dom::forms::actually_disabled(*slider)) {
        slider_drag.reset();
        return;
    }
    if (std::optional<SliderPlace> const place = slider_place(tab, *slider, x, y))
        move_slider(tab, *slider, *place, place->at - slider_drag->grabbed);
}

void Browser::Impl::end_slider_drag(Tab& tab)
{
    SliderDrag const drag = *slider_drag;
    slider_drag.reset();
    if (holds_control(tab, drag.control)
        && dom::forms::sanitize_value(*drag.control, "range", layout::control_value(*drag.control, &tab.controls)) != drag.before)
        tell_of_value(tab, *drag.control, false, true);
}

bool Browser::Impl::slider_key(Tab& tab, dom::Element const& slider, KeyEvent const& key)
{
    if (key.ctrl || key.alt || dom::forms::actually_disabled(slider))
        return false;
    dom::forms::NumberRange const range = dom::forms::range_of(slider);
    css::ComputedStyle const* const style = style_in_tab(tab, slider);
    bool const upright = style && style->writing_mode != css::WritingMode::HorizontalTb;
    bool const rtl = style && style->direction == css::Direction::Rtl;
    double const now = dom::forms::value_as_number("range", dom::forms::sanitize_value(slider, "range", layout::control_value(slider, &tab.controls)));
    double const step = range.step.value_or((range.max - range.min) / 100);
    double const page = std::max(step, (range.max - range.min) / 10);
    double to = now;
    switch (key.key) {
    case Key::Left: to = now + (rtl && !upright ? step : -step); break;
    case Key::Right: to = now + (rtl && !upright ? -step : step); break;
    // In upright text the low end is at the top, unless it reads up.
    case Key::Up: to = now + (upright && !rtl ? -step : step); break;
    case Key::Down: to = now + (upright && !rtl ? step : -step); break;
    case Key::PageUp: to = now + page; break;
    case Key::PageDown: to = now - page; break;
    case Key::Home: to = range.min; break;
    case Key::End: to = range.max; break;
    default: return false;
    }
    set_by_reader(tab, slider, dom::forms::number_text(dom::forms::value_in_range(range, to)), true);
    return true;
}

bool Browser::Impl::spin(Tab& tab, dom::Element const& control, bool up)
{
    if (dom::forms::actually_disabled(control) || control.has_attribute("readonly"))
        return false;
    std::string const value = layout::control_value(control, &tab.controls);
    dom::forms::Stepped const made = dom::forms::stepped_value(control, value, up ? 1 : -1);
    std::string next = made.value;
    if (made.outcome == dom::forms::Stepped::Outcome::NoStep) {
        double number = dom::forms::value_as_number("number", value);
        number = (std::isnan(number) ? 0 : number) + (up ? 1 : -1);
        number = std::max(number, dom::forms::number_attribute(control, "min").value_or(number));
        number = std::min(number, dom::forms::number_attribute(control, "max").value_or(number));
        next = dom::forms::number_text(number);
    } else if (made.outcome != dom::forms::Stepped::Outcome::Moved) {
        return false;
    }
    commit_text_change(tab);
    bool const changed = set_by_reader(tab, control, next, true);
    if (changed && holds_control(tab, &control))
        select_all_in_control(tab);
    return changed;
}

bool Browser::Impl::press_side_button(Tab& tab, int x, int y)
{
    using Side = layout::Fragment::ControlBox::SideButton;
    dom::Element const* const control = control_at(x, y);
    if (!control || layout::control_kind(*control) != layout::ControlKind::Text || !on_side_button(tab, *control, x, y))
        return false;
    Side const side = control_fragment(tab, *control).first->control->side;
    focus_control(tab, control, false);
    relayout(tab);
    if (!holds_control(tab, control))
        return true;
    if (side == Side::Clear) {
        field_edit(tab, *control, "deleteContent", 0, field_text(tab, *control).size(), {});
        commit_text_change(tab);
        if (bindings::Realm* const realm = holds_control(tab, control) ? realm_for(tab, *control) : nullptr) {
            realm->dispatch_event(const_cast<dom::Element*>(control), "search", bindings::Realm::EventInit { true, false, false });
            ensure_fresh(tab);
        }
        return true;
    }
    if (side == Side::Spin) {
        std::optional<Rect> const at = control_rect(tab, *control);
        bool const up = at && y < at->y + at->height / 2;
        spin_hold = SpinHold { control, up, script_now() + 400 };
        spin(tab, *control, up);
    }
    return true;
}

bool Browser::Impl::on_side_button(Tab& tab, dom::Element const& control, int x, int y) const
{
    using Side = layout::Fragment::ControlBox::SideButton;
    auto const [box, origin] = control_fragment(tab, control);
    if (!box || box->control->side == Side::None)
        return false;
    bool const rtl = box->style && box->style->direction == css::Direction::Rtl;
    layout::Fragment::ControlBox::Span const at = layout::side_button_box(*box->control, rtl, scale);
    ChromeLayout const c = layout_chrome();
    float const px = static_cast<float>(x - c.content.x) - origin.first;
    float const py = static_cast<float>(y - c.content.y + tab.scroll_y) - origin.second;
    return px >= at.x0 && px < at.x1 && py >= at.top && py < at.bottom;
}

bool Browser::Impl::advance_spin()
{
    if (!spin_hold || script_now() < spin_hold->next)
        return false;
    Tab* const tab = active_tab();
    dom::Element const* const control = spin_hold->control;
    if (!tab || !holds_control(*tab, control) || !spin(*tab, *control, spin_hold->up))
        spin_hold.reset();
    if (spin_hold)
        spin_hold->next = script_now() + 60;
    return true;
}

void Browser::Impl::set_date_parts(Tab& tab, dom::Element const& control, layout::DateEdit edit)
{
    std::string const type = dom::forms::input_type(control);
    std::string const value = layout::date_value_of(type, layout::date_shows_seconds(control, &tab.controls), edit.parts);
    bool const begun = value.empty() && edit.parts != layout::DateParts {};
    state_of(tab, control).date = std::move(edit);
    control.set_reader_input(dom::Element::ReaderInput::None);
    bool const told = set_by_reader(tab, control, value, true);
    if (begun && control.reader_input() == dom::Element::ReaderInput::None)
        control.set_reader_input(dom::Element::ReaderInput::Unreadable);
    restyle_value(tab, control);
    if (!told) {
        relayout(tab);
        dirty.mark();
    }
}

bool Browser::Impl::date_key(Tab& tab, dom::Element const& control, KeyEvent const& key)
{
    if (dom::forms::actually_disabled(control) || key.ctrl)
        return false;
    bool const fixed = control.has_attribute("readonly");
    std::string const type = dom::forms::input_type(control);
    std::vector<layout::DatePart> const shown = layout::date_parts_shown(type, layout::date_shows_seconds(control, &tab.controls));
    layout::DateEdit edit = layout::date_edit(control, &tab.controls);
    edit.at = std::min(edit.at, shown.size() - 1);
    auto const go = [&](std::size_t to) {
        edit.at = to;
        edit.typed.clear();
        state_of(tab, control).date = edit;
        relayout(tab);
        dirty.mark();
        return true;
    };
    if (key.key == Key::F4 || key.key == Key::Space || (key.alt && key.key == Key::Down)) {
        if (!fixed)
            show_picker(tab, control);
        return true;
    }
    if (key.alt)
        return false;
    layout::DatePart const part = shown[edit.at];
    switch (key.key) {
    case Key::Left: return go(edit.at > 0 ? edit.at - 1 : 0);
    case Key::Right: return go(std::min(edit.at + 1, shown.size() - 1));
    case Key::Home: return go(0);
    case Key::End: return go(shown.size() - 1);
    case Key::Tab:
        // Tab goes through the parts and then on from the field.
        if (key.shift ? edit.at == 0 : edit.at + 1 == shown.size()) {
            if (state_of(tab, control).date)
                state_of(tab, control).date->typed.clear();
            return false;
        }
        return go(key.shift ? edit.at - 1 : edit.at + 1);
    case Key::Enter: submit_from(tab, control); return true;
    case Key::Up:
    case Key::Down: {
        if (fixed)
            return true;
        auto const [least, most] = layout::date_part_range(part);
        int& number = edit.parts[part];
        if (number < 0)
            number = layout::date_parts_of(type, date_now(type))[part];
        else if (key.key == Key::Up)
            number = number >= most ? least : number + 1;
        else
            number = number <= least ? most : number - 1;
        edit.typed.clear();
        set_date_parts(tab, control, std::move(edit));
        return true;
    }
    case Key::Backspace:
    case Key::Delete:
        if (fixed)
            return true;
        edit.parts[part] = -1;
        edit.typed.clear();
        set_date_parts(tab, control, std::move(edit));
        return true;
    default: return false;
    }
}

std::string Browser::Impl::date_now(std::string const& type) const
{
    double const now = local_now_ms();
    double const day = std::floor(now / 86400000.0) * 86400000.0;
    if (type == "month") {
        WallTime const at = local_time(unix_now());
        return dom::forms::date_like_text(type, (at.year - 1970) * 12 + at.month - 1).value_or("");
    }
    return dom::forms::date_like_text(type, type == "time" ? now - day : type == "date" || type == "week" ? day : now).value_or("");
}

double Browser::Impl::local_now_ms() const
{
    WallTime const at = local_time(unix_now());
    char text[32];
    std::snprintf(text, sizeof text, "%04d-%02d-%02dT%02d:%02d", at.year, at.month, at.day, at.hour, at.minute);
    return dom::forms::value_as_number("datetime-local", text);
}

void Browser::Impl::type_in_date(Tab& tab, dom::Element const& control, char32_t code_point)
{
    if (dom::forms::actually_disabled(control) || control.has_attribute("readonly"))
        return;
    std::string const type = dom::forms::input_type(control);
    std::vector<layout::DatePart> const shown = layout::date_parts_shown(type, layout::date_shows_seconds(control, &tab.controls));
    layout::DateEdit edit = layout::date_edit(control, &tab.controls);
    edit.at = std::min(edit.at, shown.size() - 1);
    layout::DatePart const part = shown[edit.at];
    auto const on = [&] {
        edit.typed.clear();
        edit.at = std::min(edit.at + 1, shown.size() - 1);
    };
    if (part == layout::DatePart::Half) {
        char32_t const letter = to_lowercase(code_point);
        if (letter != U'a' && letter != U'p')
            return;
        edit.parts[part] = letter == U'p' ? 1 : 0;
    } else if (code_point >= U'0' && code_point <= U'9') {
        auto const [least, most] = layout::date_part_range(part);
        std::size_t const figures = part == layout::DatePart::Year ? 4 : 2;
        edit.typed += static_cast<char>(code_point);
        int const number = std::atoi(edit.typed.c_str());
        // (An hour typed on a clock of twenty-four is taken for what it is.)
        if (part == layout::DatePart::Hour && number > 12 && number < 24) {
            edit.parts[part] = number - 12;
            edit.parts[layout::DatePart::Half] = 1;
        } else if (part == layout::DatePart::Hour && number == 0 && edit.typed.size() == figures) {
            edit.parts[part] = 12;
            edit.parts[layout::DatePart::Half] = 0;
        } else if (number < least) {
            // A leading zero says nothing yet.
            if (edit.typed.size() >= figures)
                edit.typed.clear();
            state_of(tab, control).date = std::move(edit);
            return;
        } else {
            edit.parts[part] = std::min(number, most);
        }
        if (edit.typed.size() >= figures || (part != layout::DatePart::Year && part != layout::DatePart::Hour && number * 10 > most)
            || (part == layout::DatePart::Hour && number > 2))
            on();
    } else if (std::u32string_view(U"/-.:, ").find(code_point) != std::u32string_view::npos && !edit.typed.empty()) {
        on();
    } else if (type == "month" && part == layout::DatePart::Month) {
        // A month by its first letter, the next that has it each time.
        char32_t const letter = to_lowercase(code_point);
        int const from = std::max(0, edit.parts[part]);
        for (int i = 1; i <= 12; ++i) {
            int const month = (from + i - 1) % 12 + 1;
            layout::DateParts named;
            named[layout::DatePart::Month] = month;
            std::string const words = layout::date_pieces("month", false, named).front().text;
            if (to_lowercase(static_cast<char32_t>(words[0])) == letter) {
                edit.parts[part] = month;
                break;
            }
        }
    } else {
        return;
    }
    set_date_parts(tab, control, std::move(edit));
}

void Browser::Impl::press_date(Tab& tab, dom::Element const& control, int x, int y)
{
    focus_control(tab, &control, false);
    relayout(tab);
    ensure_fresh(tab);
    if (!holds_control(tab, &control))
        return;
    // A page that styles the calendar's button away to nothing, laid
    // over the whole field, has the whole field open the calendar.
    css::ComputedStyle const* const style = style_in_tab(tab, control);
    bool const anywhere = style && style->control_fill && style->control_fill->position == css::Position::Absolute && style->control_fill->display != css::Display::None;
    if (anywhere || on_side_button(tab, control, x, y)) {
        show_picker(tab, control);
        return;
    }
    // The part pressed on, or the nearest before it, takes the keys.
    std::optional<std::size_t> const under = field_index_at(tab, control, x, y);
    if (!under)
        return;
    layout::DateEdit edit = layout::date_edit(control, &tab.controls);
    std::size_t offset = 0;
    std::size_t part = 0;
    for (layout::DatePiece const& piece : layout::date_pieces(dom::forms::input_type(control), layout::date_shows_seconds(control, &tab.controls), edit.parts)) {
        if (piece.part) {
            if (offset <= *under)
                edit.at = part;
            ++part;
        }
        offset += piece.text.size();
    }
    edit.typed.clear();
    state_of(tab, control).date = std::move(edit);
    relayout(tab);
    dirty.mark();
}

void Browser::Impl::tell_problem(Tab& tab, dom::Element const& field)
{
    if (&tab != active_tab())
        return;
    double const reading = 50.0 * static_cast<double>(dom::forms::validation_message(field).size());
    field_problem = FieldProblem { &field, script_now() + std::max(5000.0, reading) };
    dirty.mark();
}

void Browser::Impl::drop_field_problem()
{
    if (!field_problem)
        return;
    field_problem.reset();
    dirty.mark();
}

bool Browser::Impl::advance_field_problem()
{
    if (!field_problem || script_now() < field_problem->until)
        return false;
    drop_field_problem();
    return true;
}

std::optional<FieldMessage> Browser::Impl::own_field_message()
{
    if (!field_problem)
        return std::nullopt;
    Tab* const tab = active_tab();
    FieldMessage message;
    if (tab && tab->controls.focused == field_problem->field && holds_control(*tab, field_problem->field)
        && !dom::forms::actually_disabled(*field_problem->field))
        message.text = dom::forms::validation_message(*field_problem->field);
    if (message.text.empty()) {
        drop_field_problem();
        return std::nullopt;
    }
    std::optional<Rect> const at = element_rect(*tab, *field_problem->field);
    if (!at)
        return std::nullopt;
    message.field = *at;
    return message;
}

std::optional<FieldMessage> Browser::Impl::front_field_message()
{
    if (!pages_in_engines)
        return engine_self ? std::nullopt : own_field_message();
    Tab const* const front = active_tab();
    std::optional<FieldMessage> message = front ? front->page_field_message : std::nullopt;
    if (message) {
        Rect const content = layout_chrome().content;
        message->field.x += content.x;
        message->field.y += content.y;
    }
    return message;
}

std::optional<PickerTold> Browser::Impl::front_picker()
{
    if (downloads_panel_placed())
        return downloads_panel->told();
    if (!pages_in_engines)
        return engine_self ? std::nullopt : own_picker();
    Tab const* const front = active_tab();
    std::optional<PickerTold> told = front ? front->page_picker : std::nullopt;
    if (told) {
        Rect const content = layout_chrome().content;
        auto const move = [&content](Rect& box) {
            box.x += content.x;
            box.y += content.y;
        };
        move(told->box);
        for (PickerPart& part : told->parts)
            move(part.box);
    }
    return told;
}

std::optional<Rect> Browser::Impl::element_rect(Tab& tab, dom::Element const& element) const
{
    if (std::optional<Rect> const control = control_rect(tab, element))
        return control;
    std::vector<FrameStep> const chain = frames_to(tab, frame_holding_in(tab.frames, element.document()));
    std::optional<bindings::LayoutBox> const box = bindings::find_element_box(chain.empty() ? tab.layout.root : chain.back().view->layout.root,
        element, chain.empty() ? tab.styles : chain.back().view->styles);
    if (!box)
        return std::nullopt;
    auto const [across, down] = origin_of(chain);
    ChromeLayout const c = layout_chrome();
    return Rect { c.content.x + static_cast<int>(std::lround(box->x + across)), c.content.y + static_cast<int>(std::lround(box->y + down)) - tab.scroll_y,
        static_cast<int>(std::lround(box->width)), static_cast<int>(std::lround(box->height)) };
}

void Browser::Impl::show_picker(Tab& tab, dom::Element const& control)
{
    if (dom::forms::actually_disabled(control))
        return;
    layout::ControlKind const kind = layout::control_kind(control);
    if (kind == layout::ControlKind::File) {
        choose_files(tab, control);
        return;
    }
    if (kind != layout::ControlKind::Select && kind != layout::ControlKind::Color && kind != layout::ControlKind::Date)
        return;
    if (tab.controls.focused != &control)
        focus_control(tab, &control, false);
    ensure_fresh(tab);
    if (!holds_control(tab, &control) || !control_rect(tab, control))
        return;
    if (kind == layout::ControlKind::Select) {
        if (!dom::forms::is_list_box(control))
            open_select_list(tab, control);
        return;
    }
    std::string const type = dom::forms::input_type(control);
    if (kind == layout::ControlKind::Date && control.has_attribute("readonly"))
        return;
    close_menus();
    OpenPicker made;
    made.control = &control;
    made.given = dom::forms::sanitize_value(control, type, layout::control_value(control, &tab.controls));
    if (kind == layout::ControlKind::Color) {
        std::vector<std::string> colors;
        for (std::string const& value : dom::forms::suggested_values(control)) {
            if (css::parse_color_text(value))
                colors.push_back(value);
        }
        made.picker = make_color_picker(made.given, control.has_attribute("alpha"), made.given.starts_with("color(display-p3"), std::move(colors));
    } else {
        DatePickerLimits limits;
        auto const limit = [&](char const* name) -> std::optional<double> {
            dom::Attr const* const attribute = control.find_attribute(name);
            double const number = attribute ? dom::forms::value_as_number(type, attribute->value) : std::nan("");
            return std::isnan(number) ? std::nullopt : std::optional<double>(number);
        };
        limits.min = limit("min");
        limits.max = limit("max");
        limits.step = layout::date_shows_seconds(control, &tab.controls) ? 1000
                                                                        : dom::forms::number_attribute(control, "step").value_or(60) * 1000;
        made.picker = make_date_picker(type, made.given, limits, local_now_ms());
    }
    open_picker = std::move(made);
    picker_placed();
    refresh_hover();
    dirty.mark();
}

bool Browser::Impl::picker_placed()
{
    if (!open_picker)
        return false;
    Tab* const tab = active_tab();
    std::optional<Rect> const at = tab && holds_control(*tab, open_picker->control) && tab->controls.focused == open_picker->control
        ? control_rect(*tab, *open_picker->control)
        : std::nullopt;
    if (!at) {
        open_picker.reset();
        picker_held = false;
        dirty.mark();
        return false;
    }
    open_picker->picker->place(*at, layout_chrome().content, chooser_look());
    return true;
}

void Browser::Impl::picker_acted()
{
    dirty.mark();
    Tab* const tab = active_tab();
    if (!open_picker || !tab)
        return;
    dom::Element const& control = *open_picker->control;
    bool const done = open_picker->picker->done();
    if (std::string const value = open_picker->picker->value(); value != open_picker->given) {
        open_picker->given = value;
        // A color's change event waits until the picker closes: it goes
        // through many on the way to one.
        bool const settled = layout::control_kind(control) != layout::ControlKind::Color;
        open_picker->committed = settled;
        state_of(*tab, control).date.reset();
        set_by_reader(*tab, control, value, settled);
    }
    if (done)
        close_picker();
}

void Browser::Impl::close_picker()
{
    if (!open_picker)
        return;
    OpenPicker const closed = std::move(*open_picker);
    open_picker.reset();
    picker_held = false;
    dirty.mark();
    Tab* const tab = active_tab();
    if (!closed.committed && tab && holds_control(*tab, closed.control))
        tell_of_value(*tab, *closed.control, false, true);
}

void Browser::Impl::open_select_list(Tab& tab, dom::Element const& select)
{
    std::optional<Rect> const at = control_rect(tab, select);
    if (!at)
        return;
    std::vector<layout::SelectRow> const rows = rows_of(tab, select);
    std::vector<MenuItem> items;
    std::optional<std::size_t> selected;
    for (layout::SelectRow const& row : rows) {
        MenuItem item;
        item.label = row.label;
        item.enabled = !row.disabled;
        item.heading = !row.option && !row.line;
        item.indented = row.grouped;
        item.blank = !row.line && row.label.empty();
        if (row.option) {
            // (The focus is on the select while its list is open: one
            // the page took away meanwhile no longer has it.)
            item.run = [this, control = &select, option = row.option] {
                Tab* const now = active_tab();
                if (now && now->document && now->controls.focused == control && option->is_connected())
                    choose_in_select(*now, *control, { option });
            };
        }
        if (row.selected)
            selected = items.size();
        items.push_back(std::move(item));
    }
    if (items.empty())
        return;
    close_menus();
    MenuLevel level;
    level.items = std::move(items);
    level.x = at->x;
    level.y = at->bottom();
    level.above = std::max(0, at->y);
    level.least_width = at->width;
    level.most_rows = 20;
    level.highlighted = selected;
    menus.push_back(std::move(level));
    select_list = &select;
    typed_ahead.clear();
    if (selected) {
        // The selected row in the middle of a long list.
        ChromeLayout const c = layout_chrome();
        std::size_t const half = c.menus.empty() ? 0 : c.menus.back().rows.size() / 2;
        menus.back().first_row = *selected > half ? *selected - half : 0;
        menus.back().first_row = std::min(menus.back().first_row, last_first_row(menus.back(), c.menus.back()));
    }
    refresh_hover();
    dirty.mark();
}

void Browser::Impl::select_list_key(KeyEvent const& key)
{
    MenuLevel& level = menus.back();
    std::optional<std::size_t> const at = level.highlighted;
    auto const step = [&](bool forwards, std::size_t count) {
        std::optional<std::size_t> to = at;
        for (std::size_t i = 0; i < count; ++i) {
            std::optional<std::size_t> const next = next_choosable(level.items, to, forwards);
            // The list has ends: it does not go round.
            if (!next || (to && (forwards ? *next <= *to : *next >= *to)))
                break;
            to = next;
        }
        level.highlighted = to;
    };
    switch (key.key) {
    case Key::Escape:
    case Key::F4:
        close_menus();
        return;
    case Key::Down:
    case Key::Up:
        if (key.alt) {
            close_menus();
            return;
        }
        step(key.key == Key::Down, 1);
        break;
    case Key::Right: step(true, 1); break;
    case Key::Left: step(false, 1); break;
    case Key::PageDown: step(true, 10); break;
    case Key::PageUp: step(false, 10); break;
    case Key::Home: level.highlighted = next_choosable(level.items, std::nullopt, true); break;
    case Key::End: level.highlighted = next_choosable(level.items, std::nullopt, false); break;
    case Key::Enter:
    case Key::Tab:
        if (at)
            choose_menu_item_at(menus.size() - 1, *at, true);
        else
            close_menus();
        return;
    default:
        break;
    }
    show_highlighted_row();
    dirty.mark();
}

std::vector<dom::Element const*> Browser::Impl::open_options(Tab& tab, dom::Element const& select)
{
    std::vector<dom::Element const*> out;
    for (layout::SelectRow const& row : rows_of(tab, select)) {
        if (row.option && !row.disabled)
            out.push_back(row.option);
    }
    return out;
}

bool Browser::Impl::select_key(Tab& tab, dom::Element const& select, KeyEvent const& key)
{
    if (dom::forms::actually_disabled(select) || key.ctrl)
        return false;
    if (dom::forms::is_list_box(select))
        return list_box_key(tab, select, key);
    bool const arrow = key.key == Key::Up || key.key == Key::Down;
    if (key.key == Key::Space || key.key == Key::Enter || key.key == Key::F4 || (arrow && key.alt)) {
        open_select_list(tab, select);
        return true;
    }
    std::vector<dom::Element const*> const options = open_options(tab, select);
    std::vector<dom::Element const*> const selected = layout::selected_options(select, &tab.controls);
    auto const at = selected.empty() ? options.end() : std::find(options.begin(), options.end(), selected.front());
    std::ptrdiff_t const count = std::ssize(options);
    std::ptrdiff_t const now = at == options.end() ? -1 : at - options.begin();
    std::ptrdiff_t next = now;
    switch (key.key) {
    case Key::Down:
    case Key::Right: next = now + 1; break;
    case Key::Up:
    case Key::Left: next = now - 1; break;
    case Key::PageDown: next = now + 10; break;
    case Key::PageUp: next = now - 10; break;
    case Key::Home: next = 0; break;
    case Key::End: next = count - 1; break;
    default: return false;
    }
    if (count > 0)
        choose_in_select(tab, select, { options[static_cast<std::size_t>(std::clamp(next, std::ptrdiff_t { 0 }, count - 1))] });
    return true;
}

void Browser::Impl::type_at_select(Tab& tab, dom::Element const& select, char32_t code_point)
{
    if (dom::forms::actually_disabled(select))
        return;
    std::vector<dom::Element const*> const options = open_options(tab, select);
    std::vector<dom::Element const*> const selected = layout::selected_options(select, &tab.controls);
    std::vector<std::string> labels;
    std::optional<std::size_t> now;
    for (dom::Element const* const option : options) {
        if (!selected.empty() && option == selected.front())
            now = labels.size();
        labels.push_back(dom::forms::option_label(*option));
    }
    if (std::optional<std::size_t> const found = find_as_typed(code_point, labels, now)) {
        choose_in_select(tab, select, { options[*found] });
        show_in_list_box(tab, select, *options[*found]);
    }
}

bool Browser::Impl::begins_a_number(std::u32string_view text)
{
    std::size_t at = 0;
    auto const sign = [&] {
        if (at < text.size() && (text[at] == U'-' || text[at] == U'+'))
            ++at;
    };
    auto const figures = [&] {
        while (at < text.size() && text[at] >= U'0' && text[at] <= U'9')
            ++at;
    };
    sign();
    figures();
    if (at < text.size() && text[at] == U'.')
        ++at;
    figures();
    if (at < text.size() && (text[at] == U'e' || text[at] == U'E')) {
        ++at;
        sign();
        figures();
    }
    return at == text.size();
}

void Browser::Impl::type_into_control(char32_t code_point)
{
    Tab* const tab = tab_with_focused_control();
    if (!tab)
        return;
    dom::Element const& control = *tab->controls.focused;
    if (layout::is_control(control) && layout::control_kind(control) == layout::ControlKind::Select) {
        type_at_select(*tab, control, code_point);
        return;
    }
    if (layout::is_control(control) && layout::control_kind(control) == layout::ControlKind::Date) {
        type_in_date(*tab, control, code_point);
        return;
    }
    // A number field takes only what a number is written with, where it
    // may stand in one.
    if (control.is_html("input") && dom::forms::input_type(control) == "number") {
        std::u32string text = field_text(*tab, control);
        dom::forms::TextSelection const at = field_selection(*tab, control);
        text.replace(at.start, at.end - at.start, 1, code_point);
        if (!begins_a_number(text))
            return;
    }
    if (!layout::is_control(control) || !layout::is_text_kind(layout::control_kind(control)) || control.has_attribute("disabled")
        || control.has_attribute("readonly"))
        return;
    field_insert(*tab, control, std::u32string(1, code_point), "insertText");
}

}
