#include "ui/BrowserImpl.h"

namespace sashfold::ui {

std::shared_ptr<net::StopWhenGone> Browser::Impl::new_requests()
{
    auto made = std::make_shared<net::StopWhenGone>();
    if (engine_self)
        engine_self->follow_requests(made->stopper());
    return made;
}

net::RequestOwner Browser::Impl::with_asking_frame(net::RequestOwner owner, dom::Document* document)
{
    dom::Element const* const container = bindings::asking_frame();
    Tab* const tab = container ? tab_of(document) : nullptr;
    if (tab) {
        NavigationSpot const spot = navigation_spot(*tab, container);
        owner.frame = static_cast<std::int64_t>(spot.frame);
        owner.parent_frame = spot.parent;
        owner.document = spot.document;
        owner.parent_document = spot.parent_document;
        if (auto const seen = tab->frames_seen.find(spot.frame); seen != tab->frames_seen.end() && seen->second.requests)
            owner.stop = seen->second.requests->stopper();
    }
    return owner;
}

void Browser::Impl::stop_side_page(SidePage& page)
{
    stop_engine(page.tab->engine);
    page.tab->engine.reset();
}

void Browser::Impl::tend_offscreen_pages()
{
    if (engine_self)
        return;
    for (std::size_t at = 0; at < side_pages.size(); ++at) {
        SidePage& page = side_pages[at];
        // (A background whose page could not be loaded hears nothing.)
        if (page.background() && page.tab->current() && !page.tab->current()->error.empty())
            extensions->bus().expect_no_more(page.extension);
        if (!page.offscreen || page.reply == 0)
            continue;
        Engine const* const engine = page.tab->engine.get();
        if (!engine || (engine->threaded ? page.tab->page_loading : engine->browser->has_pending_load()) || !page.tab->current()
            || page.tab->current()->url.scheme == "about")
            continue;
        std::string const reply = "{\"type\":\"reply\",\"id\":" + std::to_string(page.reply);
        // One that did not load is no document of the extension's.
        if (!page.tab->current()->error.empty()) {
            extensions->bus().post(page.asked_by, reply + ",\"error\":\"Page failed to load.\"}");
            stop_side_page(page);
            side_pages.erase(side_pages.begin() + static_cast<std::ptrdiff_t>(at--));
            continue;
        }
        extensions->bus().post(page.asked_by, reply + ",\"result\":null}");
        page.reply = 0;
    }
}

bool Browser::Impl::flow_page_loaded(AuthFlow const& flow) const
{
    auto const its_page = std::find_if(side_pages.begin(), side_pages.end(), [&](SidePage const& page) { return page.flow == flow.number; });
    if (its_page == side_pages.end())
        return true; // gone: there is nothing to wait for
    Engine const* const engine = its_page->tab->engine.get();
    return engine && !(engine->threaded ? its_page->tab->page_loading : engine->browser->has_pending_load()) && its_page->tab->current()
        && its_page->tab->current()->url.scheme != "about";
}

bool Browser::Impl::flows_waiting() const
{
    if (engine_self || auth_flows.empty())
        return false;
    if (extensions->requests().flows_ended() != 0)
        return true;
    return std::any_of(auth_flows.begin(), auth_flows.end(), [&](AuthFlow const& flow) {
        return flow.tab == 0 && flow.reply != 0 && ((flow.ends_at_load && flow_page_loaded(flow)) || script_now() >= flow.until);
    });
}

std::optional<double> Browser::Impl::next_flow_ms() const
{
    std::optional<double> due;
    for (AuthFlow const& flow : auth_flows) {
        if (flow.tab != 0)
            continue;
        double const left = std::max(0.0, flow.until - script_now());
        if (!due || left < *due)
            due = left;
    }
    return due;
}

ext::ApiAnswer Browser::Impl::identity_call(ext::Installed const& installed, std::uint64_t caller, std::string const& method, JsonValue const& args)
{
    ext::ApiAnswer answer;
    if (method != "identity.launchWebAuthFlow") {
        answer.error = method + " is not supported yet.";
        return answer;
    }
    bool const firefox = installed.flavor == ext::Flavor::Firefox;
    JsonValue const* const details = args.get("details");
    JsonValue const* const given = details ? details->get("url") : nullptr;
    std::optional<net::Url> const url = given && given->is_string() ? net::parse_url(given->as_string()) : std::nullopt;
    if (!url || (url->scheme != "https" && url->scheme != "http")) {
        answer.error = firefox ? "details.url is invalid" : "Authorization page could not be loaded.";
        return answer;
    }
    // Where it ends: the extension's own address, and for Firefox the
    // one the page's address names (`redirect_uri`) where that is the
    // extension's, or the loopback address some services insist on.
    std::string const own = ext::identity_redirect_address(installed.id, firefox);
    std::vector<std::string> ends { own };
    if (firefox) {
        std::string const loopback = "http://127.0.0.1/mozoauth2/" + own.substr(8, 40);
        for (auto const& [name, value] : query_fields(url->query.value_or(std::string()))) {
            if (name != "redirect_uri")
                continue;
            std::optional<net::Url> const named = net::parse_url(value);
            if (!named) {
                answer.error = "redirect_uri is invalid";
                return answer;
            }
            std::string const end = named->serialize();
            if (!end.starts_with(own) && !end.starts_with(loopback)) {
                answer.error = "redirect_uri not allowed";
                return answer;
            }
            ends = { end };
            break;
        }
    }
    auto const flag = [&](std::string_view key, bool otherwise) {
        JsonValue const* const value = details ? details->get(key) : nullptr;
        return value && value->is_bool() ? value->as_bool() : otherwise;
    };
    AuthFlow flow;
    flow.number = next_flow++;
    flow.extension = installed.id;
    flow.caller = caller;
    flow.firefox = firefox;
    flow.came_from = active < tabs.size() ? tab_id(tabs[active]) : 0;
    extensions->requests().watch_flow(flow.number, std::move(ends));
    if (flag("interactive", false)) {
        // In a tab of its own, in front: the reader has something to do.
        std::vector<std::uint64_t> before;
        for (Tab& tab : tabs)
            before.push_back(tab_id(tab));
        std::string container;
        if (active < tabs.size())
            container = tabs[active].container;
        open_tab_beside(container, *net::parse_url("about:blank"), std::min(active, tabs.empty() ? 0 : tabs.size() - 1), true);
        for (Tab& tab : tabs) {
            if (std::find(before.begin(), before.end(), tab_id(tab)) != before.end())
                continue;
            // The tab is the sign-in's before its page goes anywhere:
            // its first request is watched like every later one.
            tab.flow = flow.number;
            flow.tab = tab.id;
            if (engine_of(tab))
                tell_page(tab, news::SignInFlow { flow.number });
            queue(index_of(tab), *url, Mode::Push);
            break;
        }
        if (flow.tab == 0) {
            extensions->requests().forget_flow(flow.number);
            answer.error = firefox ? "Invalid request" : "Authorization page could not be loaded.";
            return answer;
        }
    } else {
        // Without the reader: tried where nothing is shown, with the
        // reader's cookies. A service that knows them sends the page on
        // at once; one that would ask something has the answer no.
        SidePage page;
        page.extension = installed.id;
        page.revision = installed.revision;
        page.flow = flow.number;
        page.tab = std::make_unique<Tab>();
        page.tab->side = true;
        page.tab->flow = flow.number;
        page.tab->history.push_back(blank_entry());
        Tab& tab = *page.tab;
        side_pages.push_back(std::move(page));
        tell_page(tab, news::Open { url->serialize(), {} });
        flow.ends_at_load = flag("abortOnLoadForNonInteractive", true);
        JsonValue const* const wait = details ? details->get("timeoutMsForNonInteractive") : nullptr;
        double const milliseconds = wait && wait->is_number() ? std::clamp(wait->as_number(), 0.0, 60000.0) : 60000.0;
        flow.until = script_now() + milliseconds;
    }
    pending_flow = flow.number;
    auth_flows.push_back(std::move(flow));
    answer.pending = ~std::uint64_t { 0 };
    dirty.mark();
    return answer;
}

bool Browser::Impl::tend_flows()
{
    if (engine_self || auth_flows.empty())
        return false;
    for (std::size_t i = 0; i < auth_flows.size(); ++i) {
        AuthFlow& flow = auth_flows[i];
        if (flow.reply == 0)
            continue;
        std::optional<std::string> result = extensions->requests().flow_ended(flow.number);
        std::string refusal;
        Tab* its_tab = nullptr;
        for (Tab& tab : tabs) {
            if (flow.tab != 0 && tab.id == flow.tab)
                its_tab = &tab;
        }
        auto const its_page = std::find_if(side_pages.begin(), side_pages.end(), [&](SidePage const& page) { return page.flow == flow.number; });
        bool const running = static_cast<bool>(extensions->bus().context(flow.caller));
        if (!result) {
            if (!running) {
                refusal = "gone"; // nobody is left to tell
            } else if (flow.tab != 0) {
                if (!its_tab)
                    refusal = flow.firefox ? "User cancelled or denied access." : "The user did not approve access.";
            } else if (its_page == side_pages.end()) {
                refusal = flow.firefox ? "Invalid request" : "Authorization page could not be loaded.";
            } else if ((flow.ends_at_load && flow_page_loaded(flow)) || script_now() >= flow.until) {
                refusal = flow.firefox ? "Requires user interaction" : "User interaction required.";
            }
            if (refusal.empty())
                continue;
        }
        AuthFlow const done = std::move(flow);
        auth_flows.erase(auth_flows.begin() + static_cast<std::ptrdiff_t>(i));
        extensions->requests().forget_flow(done.number);
        if (its_page != side_pages.end()) {
            stop_side_page(*its_page);
            side_pages.erase(its_page);
        }
        if (its_tab) {
            // Its tab goes, and the tab the reader was on is in front again.
            close_tab(index_of(*its_tab));
            for (std::size_t at = 0; at < tabs.size(); ++at) {
                if (done.came_from != 0 && tabs[at].id == done.came_from && at != active)
                    select_tab(at);
            }
        }
        if (running) {
            extensions->bus().post(done.caller, "{\"type\":\"reply\",\"id\":" + std::to_string(done.reply)
                + (result ? ",\"result\":" + ext::json_quoted(*result) : ",\"error\":" + ext::json_quoted(refusal)) + "}");
        }
        dirty.mark();
        return true;
    }
    return false;
}

ext::ApiAnswer Browser::Impl::offscreen_call(ext::Installed const& installed, ext::Loaded const& loaded, std::uint64_t caller, std::string_view verb,
    std::optional<std::string> const& wanted)
{
    ext::ApiAnswer answer;
    if (!loaded.manifest.has_permission("offscreen")) {
        answer.error = "The extension's manifest does not ask for offscreen.";
        return answer;
    }
    auto const mine = std::find_if(side_pages.begin(), side_pages.end(),
        [&](SidePage const& page) { return page.offscreen && page.extension == installed.id; });
    if (verb == "hasDocument") {
        answer.json = mine != side_pages.end() ? "true" : "false";
    } else if (verb == "closeDocument") {
        if (mine == side_pages.end()) {
            answer.error = "No current offscreen document.";
            return answer;
        }
        // (Its thread ends when it can; the extension has no such document
        // from now on, and may make another.)
        for (ext::Context const& one : extensions->bus().contexts(installed.id)) {
            if (one.offscreen)
                extensions->bus().leave(one.id);
        }
        stop_side_page(*mine);
        side_pages.erase(mine);
    } else if (verb == "createDocument") {
        if (mine != side_pages.end()) {
            answer.error = "Only a single offscreen document may be created.";
            return answer;
        }
        std::optional<net::Url> const base = net::parse_url(installed.base_address());
        std::optional<net::Url> const url = wanted && base ? net::parse_url(*wanted, &*base) : std::nullopt;
        if (!url || url->scheme != base->scheme || url->host != base->host) {
            answer.error = "Invalid URL.";
            return answer;
        }
        SidePage page;
        page.extension = installed.id;
        page.revision = installed.revision;
        page.offscreen = true;
        page.asked_by = caller;
        page.tab = std::make_unique<Tab>();
        page.tab->side = true;
        page.tab->offscreen = true;
        page.tab->history.push_back(blank_entry());
        Tab& tab = *page.tab;
        side_pages.push_back(std::move(page));
        tell_page(tab, news::Open { url->serialize(), {} });
        answer.pending = ~std::uint64_t { 0 }; // answered when the document has loaded
        pending_offscreen = answer;
    } else {
        answer.error = "offscreen." + std::string(verb) + " is not supported yet.";
    }
    return answer;
}

std::string Browser::Impl::background_address(ext::Installed const& entry) const
{
    std::shared_ptr<ext::Loaded const> const loaded = entry.enabled ? extensions->open(entry.id) : nullptr;
    std::string const path = loaded ? ext::background_path(loaded->manifest) : std::string();
    std::optional<net::Url> const url = path.empty() ? std::nullopt : net::parse_url(entry.base_address() + path);
    return url ? url->serialize() : std::string();
}

void Browser::Impl::expect_backgrounds()
{
    for (ext::Installed const& entry : extensions->list()) {
        if (std::string url = background_address(entry); !url.empty())
            extensions->bus().expect(entry.id, std::move(url));
    }
}

void Browser::Impl::sync_extension_pages()
{
    if (engine_self)
        return;
    if (std::uint64_t const badges = extensions->requests().badge_changes(); badges != badges_seen) {
        badges_seen = badges;
        dirty.mark();
    }
    // With no threads for the pages, the backgrounds run on this one:
    // a request that waits here for a listener's answer, or a fetch
    // this thread waits for that waits for one, lets them run.
    if (!page_threads && !requests_pump_set) {
        requests_pump_set = true;
        extensions->requests().set_pump([this] { return pump_side_pages(); });
        net::set_ticket_wait_work([this] {
            if (extensions->requests().waiting())
                pump_side_pages();
        });
    }
    std::uint64_t const now = extensions->changes();
    bool const first = !startup_greeted;
    if (now == extensions_seen && !first)
        return;
    extensions_seen = now;
    startup_greeted = true;
    // An extension that made proxy settings was turned off, taken away
    // or put back: what is in force follows.
    proxy_control_changed();
    std::vector<ext::Installed> const list = extensions->list();
    // An extension that is off or gone asks for nothing more.
    if (std::erase_if(access_asks, [&](AccessAsk const& ask) {
            return std::none_of(list.begin(), list.end(), [&](ext::Installed const& one) { return one.id == ask.extension && one.enabled; });
        }) != 0)
        dirty.mark();
    sync_extension_buttons(list);
    std::erase_if(side_pages, [&](SidePage& page) {
        auto const entry = std::find_if(list.begin(), list.end(), [&](ext::Installed const& one) { return one.id == page.extension; });
        bool const stays = entry != list.end() && entry->enabled && entry->revision == page.revision;
        if (!stays) {
            stop_side_page(page);
            if (page.background())
                extensions->bus().expect_no_more(page.extension);
            if (page.panel) {
                panel.reset();
                dirty.mark();
            }
            if (page.dock) {
                dock.reset();
                dirty.mark();
            }
        }
        return !stays;
    });
    // The extensions for Firefox that have stopped or started since: the
    // pages there already are told (extension_started_over_page).
    std::map<std::string, std::uint64_t> running;
    for (ext::Installed const& entry : list) {
        if (entry.enabled && entry.flavor == ext::Flavor::Firefox)
            running.emplace(entry.id, entry.revision);
    }
    // (Told where the page is: in its engine, or in this shell.)
    auto const over_page = [this](Tab& tab, std::string const& id, bool starts) {
        if (engine_of(tab))
            tell_page(tab, news::ExtensionOverPage { id, starts });
        else if (starts)
            extension_started_over_page(tab, id);
        else
            extension_stopped_over_page(tab, id);
    };
    std::vector<std::string> started;
    if (!first) {
        for (auto const& [id, revision] : extensions_running) {
            if (auto const still = running.find(id); still == running.end() || still->second != revision) {
                for (Tab& tab : tabs)
                    over_page(tab, id, false);
            }
        }
        for (auto const& [id, revision] : running) {
            if (auto const before = extensions_running.find(id); before == extensions_running.end() || before->second != revision)
                started.push_back(id);
        }
    }
    extensions_running = std::move(running);
    for (ext::Installed const& entry : list) {
        if (!entry.enabled) {
            extensions->bus().expect_no_more(entry.id);
            continue;
        }
        if (std::any_of(side_pages.begin(), side_pages.end(), [&](SidePage const& page) { return page.background() && page.extension == entry.id; }))
            continue;
        std::string const url = background_address(entry);
        if (url.empty())
            continue;
        extensions->bus().expect(entry.id, url);
        // What its background hears first: that it was installed or
        // brought up to date, or, for one that was there when the
        // browser started, that the browser started.
        if (std::optional<std::pair<std::string, std::string>> const news = extensions->take_news(entry.id)) {
            std::string details = "{\"reason\":" + ext::json_quoted(news->first);
            if (news->first == "update")
                details += ",\"previousVersion\":" + ext::json_quoted(news->second);
            extensions->bus().greet(entry.id, "{\"type\":\"event\",\"name\":\"runtime.onInstalled\",\"args\":[" + details + "}]}");
        } else if (first) {
            extensions->bus().greet(entry.id, "{\"type\":\"event\",\"name\":\"runtime.onStartup\",\"args\":[]}");
        }
        SidePage page;
        page.extension = entry.id;
        page.revision = entry.revision;
        page.tab = std::make_unique<Tab>();
        page.tab->side = true;
        page.tab->history.push_back(blank_entry());
        Tab& tab = *page.tab;
        side_pages.push_back(std::move(page));
        tell_page(tab, news::Open { url, {} });
    }
    for (std::string const& id : started) {
        for (Tab& tab : tabs)
            over_page(tab, id, true);
    }
}

std::string Browser::Impl::badge_text(ExtensionButton const& button, std::uint64_t tab) const
{
    std::string text = button.badge_for(tab);
    if (text.empty()) {
        if (std::optional<std::uint64_t> const count = extensions->requests().badge_count(button.extension, static_cast<std::int64_t>(tab));
            count && *count != 0)
            text = std::to_string(*count);
    }
    return text;
}

std::shared_ptr<Bitmap const> Browser::Impl::extension_picture(ext::Loaded const& extension, std::string const& path)
{
    if (path.empty())
        return nullptr;
    std::optional<std::vector<std::uint8_t>> const bytes = extension.package.read(path, 4u << 20);
    if (!bytes)
        return nullptr;
    std::optional<Bitmap> decoded = decode_png(*bytes, 1024u * 1024u);
    if (!decoded)
        return nullptr;
    return std::make_shared<Bitmap const>(std::move(*decoded));
}

std::optional<KeyEvent> Browser::Impl::command_chord(std::string_view text)
{
    KeyEvent chord;
    std::string key;
    while (!text.empty()) {
        std::size_t const plus = text.find('+');
        std::string part(text.substr(0, plus));
        text.remove_prefix(plus == std::string_view::npos ? text.size() : plus + 1);
        std::erase(part, ' ');
        if (part == "Ctrl" || part == "Command" || part == "MacCtrl")
            chord.ctrl = true;
        else if (part == "Alt")
            chord.alt = true;
        else if (part == "Shift")
            chord.shift = true;
        else if (key.empty())
            key = part;
        else
            return std::nullopt;
    }
    static constexpr std::pair<std::string_view, Key> named[] = {
        { "Space", Key::Space }, { "Left", Key::Left }, { "Right", Key::Right }, { "Up", Key::Up }, { "Down", Key::Down },
        { "Home", Key::Home }, { "End", Key::End }, { "PageUp", Key::PageUp }, { "PageDown", Key::PageDown }, { "Delete", Key::Delete },
        { "F4", Key::F4 }, { "F5", Key::F5 }, { "F10", Key::F10 }, { "F12", Key::F12 },
    };
    if (!chord.ctrl && !chord.alt)
        return std::nullopt;
    for (auto const& [word, which] : named) {
        if (key == word) {
            chord.key = which;
            return chord;
        }
    }
    chord.key = Key::Letter;
    if (key == "Comma")
        chord.letter = U',';
    else if (key == "Period")
        chord.letter = U'.';
    else if (key.size() == 1 && ((key[0] >= 'A' && key[0] <= 'Z') || (key[0] >= '0' && key[0] <= '9')))
        chord.letter = static_cast<char32_t>(key[0]);
    else
        return std::nullopt;
    return chord;
}

bool Browser::Impl::run_extension_command(KeyEvent const& key)
{
    if (engine_self || tabs.empty() || active >= tabs.size())
        return false;
    for (ExtensionCommand const& command : extension_commands) {
        KeyEvent const& chord = command.chord;
        if (chord.key != key.key || chord.ctrl != key.ctrl || chord.alt != key.alt || chord.shift != key.shift
            || (chord.key == Key::Letter && chord.letter != key.letter))
            continue;
        std::optional<ext::Installed> const installed = extensions->find(command.extension);
        if (!installed || !extension_sees(*installed, tabs[active]))
            continue;
        if (command.name == "_execute_sidebar_action") {
            // Firefox's name for the shortcut that opens and closes the
            // extension's sidebar.
            if (toggle_dock_of(std::string(command.extension)))
                return true;
            continue;
        }
        if (command.name.starts_with("_execute_")) {
            for (std::size_t i = 0; i < extension_buttons.size(); ++i) {
                if (extension_buttons[i].extension == command.extension) {
                    press_extension_button(i);
                    return true;
                }
            }
            continue;
        }
        std::shared_ptr<ext::Loaded const> const loaded = extensions->open(installed->id);
        if (!loaded)
            continue;
        extensions->bus().post_all(installed->id,
            "{\"type\":\"event\",\"name\":\"commands.onCommand\",\"args\":[" + ext::json_quoted(command.name) + ","
                + tab_json(tabs[active], *loaded) + "]}",
            [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; });
        return true;
    }
    return false;
}

void Browser::Impl::sync_extension_buttons(std::vector<ext::Installed> const& list)
{
    // Their commands' shortcuts, as their manifests suggest them.
    extension_commands.clear();
    for (ext::Installed const& entry : list) {
        std::shared_ptr<ext::Loaded const> const loaded = entry.enabled ? extensions->open(entry.id) : nullptr;
        for (ext::Command const& command : loaded ? loaded->manifest.commands : std::vector<ext::Command> {}) {
            if (std::optional<KeyEvent> const chord = command_chord(command.key))
                extension_commands.push_back({ entry.id, command.name, *chord });
        }
    }
    std::vector<ExtensionButton> now;
    for (ext::Installed const& entry : list) {
        if (!entry.enabled)
            continue;
        auto const had = std::find_if(extension_buttons.begin(), extension_buttons.end(),
            [&](ExtensionButton const& one) { return one.extension == entry.id && one.revision == entry.revision; });
        if (had != extension_buttons.end()) {
            now.push_back(std::move(*had));
            continue;
        }
        std::shared_ptr<ext::Loaded const> const loaded = extensions->open(entry.id);
        if (!loaded)
            continue;
        ext::ToolbarButton const* const declared = loaded->manifest.action ? &*loaded->manifest.action
            : loaded->manifest.page_action                                  ? &*loaded->manifest.page_action
                                                                            : nullptr;
        if (!declared)
            continue;
        ExtensionButton button;
        button.extension = entry.id;
        button.revision = entry.revision;
        button.name = entry.name;
        std::string const title = loaded->messages.localize(declared->title);
        button.everywhere.title = title.empty() ? entry.name : title;
        button.everywhere.popup = declared->popup;
        std::string picture = ext::pick_icon(declared->icons, 32);
        if (picture.empty())
            picture = ext::pick_icon(loaded->manifest.icons, 32);
        button.icon = extension_picture(*loaded, picture);
        now.push_back(std::move(button));
    }
    if (now.size() != extension_buttons.size() || !extension_buttons.empty())
        dirty.mark();
    extension_buttons = std::move(now);
}

std::optional<std::size_t> Browser::Impl::extension_button_at(ChromeLayout const& c, int x, int y)
{
    for (std::size_t i = 0; i < c.extension_buttons.size(); ++i) {
        if (c.extension_buttons[i].contains(x, y))
            return i;
    }
    return std::nullopt;
}

void Browser::Impl::press_extension_button(std::size_t which)
{
    if (which >= extension_buttons.size() || tabs.empty())
        return;
    // However the button was pressed — the pointer, the extension's own
    // shortcut — it is the reader's act: what the extension does on
    // hearing of it (opening its side panel, a window) may need one.
    note_activation();
    ExtensionButton const& button = extension_buttons[which];
    std::optional<ext::Installed> const installed = extensions->find(button.extension);
    std::shared_ptr<ext::Loaded const> const loaded = installed ? extensions->open(installed->id) : nullptr;
    if (!loaded)
        return;
    // Pressed again while its popup is open, the popup closes.
    if (panel && panel->extension == installed->id) {
        close_panel();
        return;
    }
    std::uint64_t const over = front_tab_for_extensions();
    if (!button.enabled_for(over))
        return;
    // Pressed for this tab: the extension is let onto the page it shows.
    for (Tab const& tab : tabs) {
        if (tab.id == over && tab.current())
            button_presses[{ installed->id, over }] = page_identity(tab.current()->url);
    }
    // Its button opens its side panel, where it asked for that
    // (sidePanel.setPanelBehavior), and closes it again.
    if (dock_on_button.contains(installed->id) && (!dock_path_of(*loaded).empty() || (dock && dock->extension == installed->id))) {
        toggle_dock(which);
        return;
    }
    std::string const popup = button.popup_for(over);
    if (popup.empty()) {
        for (Tab& tab : tabs) {
            if (tab.id == over) {
                extensions->bus().post_all(installed->id,
                    "{\"type\":\"event\",\"name\":\"action.onClicked\",\"args\":[" + tab_json(tab, *loaded) + "]}",
                    [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; });
            }
        }
        return;
    }
    std::optional<net::Url> const url = extension_destination(*loaded, popup);
    if (!url)
        return;
    open_panel(which, *installed, *url, over);
}

Browser::Impl::SidePage* Browser::Impl::panel_page()
{
    for (SidePage& side : side_pages) {
        if (side.panel)
            return &side;
    }
    return nullptr;
}

Browser::Impl::Tab* Browser::Impl::panel_tab()
{
    SidePage* const side = panel_live() ? panel_page() : nullptr;
    return side ? side->tab.get() : nullptr;
}

Browser::Impl::Tab const* Browser::Impl::panel_tab() const
{
    if (!panel_live())
        return nullptr;
    for (SidePage const& side : side_pages) {
        if (side.panel)
            return side.tab.get();
    }
    return nullptr;
}

void Browser::Impl::open_panel(std::size_t button, ext::Installed const& installed, net::Url const& url, std::uint64_t over)
{
    close_panel();
    SidePage page;
    page.extension = installed.id;
    page.revision = installed.revision;
    page.panel = true;
    page.tab = std::make_unique<Tab>();
    page.tab->side = true;
    page.tab->panel = true;
    page.tab->panel_room = Rect { 0, 0, panel_least(), panel_least() };
    // Over a private tab it is a private page of the extension's.
    for (Tab const& tab : tabs) {
        if (tab.id == over && is_private(tab.container))
            page.tab->container = tab.container;
    }
    page.tab->history.push_back(blank_entry());
    Tab& tab = *page.tab;
    side_pages.push_back(std::move(page));
    OpenPanel opened;
    opened.extension = installed.id;
    opened.button = button;
    opened.over = over;
    panel = std::move(opened);
    tell_page(tab, news::Open { url.serialize(), {} });
    dirty.mark();
}

void Browser::Impl::close_panel()
{
    if (!panel)
        return;
    panel.reset();
    std::erase_if(side_pages, [&](SidePage& page) {
        if (!page.panel)
            return false;
        stop_side_page(page);
        return true;
    });
    dirty.mark();
}

Rect Browser::Impl::panel_rect(ChromeLayout const& c) const
{
    Tab const* const tab = panel_tab();
    if (!tab)
        return Rect {};
    int const border = std::max(1, theme.border_width);
    int const wide = tab->panel_room.width + 2 * border;
    int const tall = tab->panel_room.height + 2 * border;
    Rect const anchor = panel->button < c.extension_buttons.size()
        ? c.extension_buttons[panel->button]
        : Rect { width - theme.padding - theme.button_size, c.content.y - theme.button_size, theme.button_size, theme.button_size };
    int const x = std::clamp(anchor.right() - wide, theme.padding, std::max(theme.padding, width - wide - theme.padding));
    // (Below the question an extension asks, where one is up: that is
    // not to be hidden by the popup that asks it.)
    int const under = access_asks.empty() ? anchor.bottom() : std::max(anchor.bottom(), c.permission_bar.bottom());
    return Rect { x, under + std::max(2, theme.padding / 2), wide, tall };
}

Rect Browser::Impl::panel_page_rect(ChromeLayout const& c) const
{
    Rect const outer = panel_rect(c);
    int const border = std::max(1, theme.border_width);
    return Rect { outer.x + border, outer.y + border, std::max(0, outer.width - 2 * border), std::max(0, outer.height - 2 * border) };
}

std::pair<int, int> Browser::Impl::to_panel(int x, int y) const
{
    Rect const rect = panel_page_rect(layout_chrome());
    return { x - rect.x, y - rect.y };
}

bool Browser::Impl::take_panel_picture()
{
    SidePage* const side = panel ? panel_page() : nullptr;
    Engine* const engine = side ? engine_of(*side->tab) : nullptr;
    if (!engine)
        return false;
    std::shared_ptr<PagePicture const> now;
    if (engine->threaded) {
        std::lock_guard<std::mutex> const lock(engine->mutex);
        if (engine->pictures == panel->pictures_taken)
            return false;
        panel->pictures_taken = engine->pictures;
        now = engine->picture;
    } else {
        ask(*side->tab, paint_for_shell);
        if (!panel || engine->pictures == panel->pictures_taken)
            return false;
        panel->pictures_taken = engine->pictures;
        now = engine->picture;
    }
    panel->picture = now ? now->get() : nullptr;
    dirty.mark();
    return true;
}

bool Browser::Impl::tend_panel()
{
    if (engine_self || !panel)
        return false;
    SidePage* const side = panel_page();
    if (!side || !panel_live()) {
        close_panel();
        return true;
    }
    Tab& tab = *side->tab;
    bool const took = take_panel_picture();
    if (!panel)
        return true;
    Engine const* const engine = tab.engine.get();
    bool const loading = !engine || (engine->threaded ? tab.page_loading : engine->browser->has_pending_load());
    bool const current = panel->picture && panel->picture->width() == tab.panel_room.width && panel->picture->height() == tab.panel_room.height;
    if (loading || !current || tab.panel_wants_width == 0) {
        // (A page that never gets there is shown as it is.)
        if (!panel->settled && !loading && ++panel->turns > 400) {
            panel->settled = true;
            dirty.mark();
        }
        return took;
    }
    Rect room = tab.panel_room;
    // (A document whose width goes with its room, by viewport units, could
    // have it made narrower and wider for ever: a few times are enough.)
    int const wide = std::clamp(tab.panel_wants_width, panel_least(), panel_most_width());
    if (wide > room.width || (wide < room.width && panel->narrowed < 8)) {
        panel->narrowed += wide < room.width ? 1 : 0;
        room.width = wide;
    }
    if (room.width == tab.panel_room.width)
        room.height = std::clamp(tab.panel_wants_height, panel_least(), panel_most_height());
    if (room != tab.panel_room) {
        tab.panel_room = room;
        tell_page(tab, news::Act { news::Act::What::Redraw });
        dirty.mark();
        return true;
    }
    if (!panel->settled) {
        panel->settled = true;
        dirty.mark();
        return true;
    }
    return took;
}

void Browser::Impl::paint_panel(ChromeLayout const& c)
{
    if (!panel || !panel->settled || !panel->picture || !panel_tab())
        return;
    Rect const outer = panel_rect(c);
    Rect const inner = panel_page_rect(c);
    frame.fill_rect(outer, theme.popup_border);
    frame.fill_rect(inner, theme.popup_background);
    frame.set_clip(inner);
    frame.blit(*panel->picture, inner.x, inner.y);
    frame.set_clip(std::nullopt);
}

Browser::Impl::SidePage* Browser::Impl::dock_page()
{
    for (SidePage& side : side_pages) {
        if (side.dock)
            return &side;
    }
    return nullptr;
}

Browser::Impl::Tab* Browser::Impl::dock_tab()
{
    SidePage* const side = dock ? dock_page() : nullptr;
    return side ? side->tab.get() : nullptr;
}

Browser::Impl::Tab const* Browser::Impl::dock_tab() const
{
    if (!dock)
        return nullptr;
    for (SidePage const& side : side_pages) {
        if (side.dock)
            return side.tab.get();
    }
    return nullptr;
}

int Browser::Impl::dock_wide() const
{
    int const wanted = std::clamp(dock_width > 0 ? dock_width : 360, 240, 640);
    return std::max(1, std::min(static_cast<int>(static_cast<float>(wanted) * scale), width / 2));
}

Rect Browser::Impl::dock_strip_rect(ChromeLayout const& c) const
{
    int const line = std::max(1, theme.border_width);
    return Rect { c.dock.x + line, c.dock.y, std::max(0, c.dock.width - line), std::min(theme.find_height, c.dock.height) };
}

Rect Browser::Impl::dock_page_rect(ChromeLayout const& c) const
{
    int const line = std::max(1, theme.border_width);
    Rect const strip = dock_strip_rect(c);
    return Rect { strip.x, strip.bottom() + line, strip.width, std::max(0, c.dock.bottom() - strip.bottom() - line) };
}

Rect Browser::Impl::dock_close_rect(ChromeLayout const& c) const
{
    Rect const strip = dock_strip_rect(c);
    int const size = std::min(theme.button_size, std::max(1, strip.height - 2));
    return Rect { strip.right() - theme.padding - size, strip.y + (strip.height - size) / 2, size, size };
}

Rect Browser::Impl::dock_edge_rect(ChromeLayout const& c) const
{
    int const reach = std::max(2, static_cast<int>(3 * scale));
    return c.dock.is_empty() ? Rect {} : Rect { c.dock.x - reach, c.dock.y, 2 * reach + 1, c.dock.height };
}

std::pair<int, int> Browser::Impl::to_dock(ChromeLayout const& c, int x, int y) const
{
    Rect const rect = dock_page_rect(c);
    return { x - rect.x, y - rect.y };
}

std::string Browser::Impl::dock_path_for(ext::Loaded const& loaded, std::uint64_t tab) const
{
    std::string const& id = loaded.entry.id;
    auto const here = dock_said_in_tab.find({ id, tab });
    auto const everywhere = dock_said.find(id);
    DockSaid const* const one = here != dock_said_in_tab.end() ? &here->second : nullptr;
    DockSaid const* const all = everywhere != dock_said.end() ? &everywhere->second : nullptr;
    bool const enabled = one && one->enabled ? *one->enabled : all && all->enabled ? *all->enabled : true;
    if (!enabled)
        return {};
    if (one && one->path)
        return *one->path;
    if (all && all->path)
        return *all->path;
    return loaded.manifest.side_panel;
}

std::string Browser::Impl::dock_title_of(ext::Installed const& installed, ext::Loaded const& loaded) const
{
    if (auto const set = dock_titles.find(installed.id); set != dock_titles.end())
        return set->second;
    std::string const declared = loaded.messages.localize(loaded.manifest.side_panel_title);
    return declared.empty() ? installed.name : declared;
}

void Browser::Impl::tell_of_dock(std::string const& extension, std::string const& path, bool opened)
{
    extensions->bus().post_all(extension,
        std::string("{\"type\":\"event\",\"name\":\"sidePanel.") + (opened ? "onOpened" : "onClosed") + "\",\"args\":[{\"windowId\":1,\"path\":"
            + ext::json_quoted(path) + "}]}",
        [](ext::Context const& context) { return context.kind != ext::ContextKind::Content; });
}

ext::ApiAnswer Browser::Impl::access_call(ext::Installed const& installed, ext::Loaded const& loaded, std::uint64_t caller, std::string const& method, JsonValue const& args)
{
    ext::ApiAnswer answer;
    bool const firefox = installed.flavor == ext::Flavor::Firefox;
    std::string problem;
    std::optional<ext::Access> const wanted = ext::read_access(args, problem);
    if (!wanted) {
        answer.error = problem;
        return answer;
    }
    if (method == "permissions.remove") {
        // Only what was granted since can be given back. Chrome's
        // refuses the rest; Firefox's leaves it as it was.
        bool required = false;
        for (std::string const& permission : wanted->permissions) {
            auto const& added = loaded.added.permissions;
            required = required || (loaded.manifest.has_permission(permission) && std::find(added.begin(), added.end(), permission) == added.end());
        }
        for (ext::MatchPattern const& held : loaded.manifest.host_permissions) {
            auto const& added = loaded.added.origins;
            required = required || (std::find(added.begin(), added.end(), held) == added.end()
                && std::any_of(wanted->origins.begin(), wanted->origins.end(), [&](ext::MatchPattern const& one) { return one.covers(held); }));
        }
        if (required && !firefox) {
            answer.error = "You cannot remove required permissions.";
            return answer;
        }
        extensions->revoke(installed.id, *wanted);
        answer.json = "true";
        return answer;
    }
    if (method != "permissions.request") {
        answer.error = method + " is not supported yet.";
        return answer;
    }
    // (The press that opened a popup is not one in it: a page asks from
    // what the reader did since it was there.)
    std::optional<ext::Context> const asking = extensions->bus().context(caller);
    // (Under a harness the answer is planned and the act is not: it has the
    // test API to act with.)
    bool const acted = (planned_access && !extensions->testing()) || (std::chrono::steady_clock::now() < activation_until
        && (!asking || asking->kind != ext::ContextKind::Page || activation_until - activation_lasts >= asking->joined));
    if (!acted) {
        answer.error = firefox ? "permissions.request may only be called from a user input handler"
                               : "This function must be called during a user gesture";
        return answer;
    }
    if (std::optional<std::string> const left_out = ext::not_offered(loaded.manifest, *wanted)) {
        answer.error = firefox ? "Cannot request permission " + *left_out + " since it was not declared in the manifest"
                               : "Only permissions specified in the manifest may be requested.";
        return answer;
    }
    ext::Access const missing = ext::missing_from(loaded.manifest, *wanted);
    std::vector<std::string> lines = ext::access_warnings(missing);
    if (lines.empty()) {
        if (!missing.empty())
            extensions->grant(installed.id, missing);
        answer.json = "true";
        return answer;
    }
    if (planned_access) {
        answer.json = *planned_access && extensions->grant(installed.id, missing) ? "true" : "false";
        return answer;
    }
    if (std::any_of(access_asks.begin(), access_asks.end(), [&](AccessAsk const& ask) { return ask.extension == installed.id; })) {
        answer.error = "Another request for permissions is waiting for its answer.";
        return answer;
    }
    access_asks.push_back(AccessAsk { installed.id, installed.name, caller, 0, missing, std::move(lines), std::chrono::steady_clock::now() });
    pending_access = true;
    dirty.mark();
    return answer;
}

void Browser::Impl::answer_access_ask(bool allowed)
{
    if (access_asks.empty())
        return;
    AccessAsk const ask = std::move(access_asks.front());
    access_asks.pop_front();
    if (!access_asks.empty())
        access_asks.front().asked = std::chrono::steady_clock::now(); // it comes up now
    bool const done = allowed && extensions->grant(ask.extension, ask.wanted).has_value();
    extensions->bus().post(ask.caller,
        "{\"type\":\"reply\",\"id\":" + std::to_string(ask.reply) + ",\"result\":" + (done ? "true" : "false") + "}");
    dirty.mark();
}

ext::ApiAnswer Browser::Impl::side_panel_call(ext::Installed const& installed, ext::Loaded const& loaded, std::string const& method, JsonValue const& args)
{
    ext::ApiAnswer answer;
    JsonValue const* const details = args.get("details");
    JsonValue const* const named = details ? details->get("tabId") : nullptr;
    std::uint64_t const tab = named && named->is_number() && named->as_number() > 0 ? static_cast<std::uint64_t>(named->as_number()) : 0;
    std::uint64_t const asked_of = tab != 0 ? tab : front_tab_for_extensions();
    std::string const& id = installed.id;
    bool const ours = dock && dock->extension == id;
    auto const open_here = [&]() {
        std::string const path = dock_path_for(loaded, front_tab_for_extensions());
        if (path.empty()) {
            answer.error = "No active side panel for tabId: " + std::to_string(front_tab_for_extensions());
            return;
        }
        // Only when the reader has just acted: a panel does not open by itself.
        if (std::chrono::steady_clock::now() >= activation_until) {
            // (In each browser's own words: a script may test for them.)
            answer.error = args.get("sidebar") ? "sidebarAction." + method.substr(method.find('.') + 1) + " may only be called from a user input handler"
                                               : "`sidePanel.open()` may only be called in response to a user gesture.";
            return;
        }
        if (!ours)
            open_dock(installed, loaded, path);
    };
    if (method == "sidePanel.setOptions") {
        DockSaid& said = tab != 0 ? dock_said_in_tab[{ id, tab }] : dock_said[id];
        if (JsonValue const* const path = details ? details->get("path") : nullptr; path && path->is_string())
            said.path = path->as_string();
        if (JsonValue const* const enabled = details ? details->get("enabled") : nullptr; enabled && enabled->is_bool())
            said.enabled = enabled->as_bool();
    } else if (method == "sidePanel.getOptions") {
        std::string const path = dock_path_for(loaded, asked_of);
        answer.json = "{\"enabled\":" + std::string(path.empty() && !loaded.manifest.side_panel.empty() ? "false" : "true");
        if (!path.empty())
            answer.json += ",\"path\":" + ext::json_quoted(path);
        if (tab != 0)
            answer.json += ",\"tabId\":" + std::to_string(tab);
        answer.json += "}";
    } else if (method == "sidePanel.setPanelBehavior") {
        if (JsonValue const* const on = details ? details->get("openPanelOnActionClick") : nullptr; on && on->is_bool()) {
            if (on->as_bool())
                dock_on_button.insert(id);
            else
                dock_on_button.erase(id);
        }
    } else if (method == "sidePanel.getPanelBehavior") {
        answer.json = std::string("{\"openPanelOnActionClick\":") + (dock_on_button.contains(id) ? "true" : "false") + "}";
    } else if (method == "sidePanel.open") {
        open_here();
    } else if (method == "sidePanel.close") {
        if (ours)
            close_dock();
    } else if (method == "sidePanel.toggle") {
        if (ours)
            close_dock();
        else
            open_here();
    } else if (method == "sidePanel.isOpen") {
        answer.json = ours ? "true" : "false";
    } else if (method == "sidePanel.getPanel") {
        std::string const path = dock_path_for(loaded, asked_of);
        std::optional<net::Url> const url = path.empty() ? std::nullopt : extension_destination(loaded, path);
        answer.json = ext::json_quoted(url ? url->serialize() : std::string());
    } else if (method == "sidePanel.setTitle") {
        JsonValue const* const title = details ? details->get("title") : nullptr;
        if (title && title->is_string())
            dock_titles[id] = title->as_string();
        else
            dock_titles.erase(id);
        if (ours)
            dock->title = dock_title_of(installed, loaded);
    } else if (method == "sidePanel.getTitle") {
        answer.json = ext::json_quoted(dock_title_of(installed, loaded));
    } else if (method == "sidePanel.setIcon") {
        // (The strip shows the extension's own picture.)
    } else if (method == "sidePanel.getLayout") {
        answer.json = "{\"side\":\"right\"}";
    } else {
        answer.error = method + " is not supported yet.";
    }
    dirty.mark();
    return answer;
}

void Browser::Impl::open_dock(ext::Installed const& installed, ext::Loaded const& loaded, std::string const& path)
{
    std::optional<net::Url> const url = path.empty() ? std::nullopt : extension_destination(loaded, path);
    if (!url)
        return;
    close_dock();
    SidePage page;
    page.extension = installed.id;
    page.revision = installed.revision;
    page.dock = true;
    page.tab = std::make_unique<Tab>();
    page.tab->side = true;
    page.tab->panel = true;
    page.tab->docked = true;
    page.tab->panel_room = Rect { 0, 0, dock_wide(), std::max(1, height / 2) };
    page.tab->history.push_back(blank_entry());
    Tab& tab = *page.tab;
    side_pages.push_back(std::move(page));
    OpenDock opened;
    opened.extension = installed.id;
    opened.path = path;
    opened.title = dock_title_of(installed, loaded);
    for (ExtensionButton const& button : extension_buttons) {
        if (button.extension == installed.id)
            opened.icon = button.icon;
    }
    // An extension with no button on the toolbar still has a picture.
    if (!opened.icon)
        opened.icon = extension_picture(loaded, ext::pick_icon(loaded.manifest.icons, 32));
    dock = std::move(opened);
    tell_page(tab, news::Open { url->serialize(), {} });
    tell_of_dock(installed.id, path, true);
    dirty.mark();
}

void Browser::Impl::close_dock()
{
    if (!dock)
        return;
    tell_of_dock(dock->extension, dock->path, false);
    dock.reset();
    std::erase_if(side_pages, [&](SidePage& page) {
        if (!page.dock)
            return false;
        stop_side_page(page);
        return true;
    });
    dirty.mark();
}

bool Browser::Impl::toggle_dock_of(std::string const& id)
{
    std::optional<ext::Installed> const installed = extensions->find(id);
    std::shared_ptr<ext::Loaded const> const loaded = installed && installed->enabled ? extensions->open(installed->id) : nullptr;
    if (!loaded)
        return false;
    if (dock && dock->extension == installed->id) {
        close_dock();
        return true;
    }
    std::string const path = dock_path_of(*loaded);
    if (path.empty())
        return false;
    open_dock(*installed, *loaded, path);
    return dock.has_value();
}

void Browser::Impl::dock_at_install(std::string const& id)
{
    std::optional<ext::Installed> const installed = extensions->find(id);
    std::shared_ptr<ext::Loaded const> const loaded = installed && installed->enabled ? extensions->open(installed->id) : nullptr;
    if (loaded && loaded->manifest.side_panel_at_install && !loaded->manifest.side_panel.empty())
        open_dock(*installed, *loaded, loaded->manifest.side_panel);
}

std::vector<std::pair<std::string, std::string>> Browser::Impl::docks_offered()
{
    std::vector<std::pair<std::string, std::string>> offered;
    for (ext::Installed const& entry : extensions->list()) {
        std::shared_ptr<ext::Loaded const> const loaded = entry.enabled ? extensions->open(entry.id) : nullptr;
        if (loaded && (!dock_path_of(*loaded).empty() || (dock && dock->extension == entry.id)))
            offered.emplace_back(entry.id, dock_title_of(entry, *loaded));
    }
    return offered;
}

bool Browser::Impl::take_dock_picture()
{
    SidePage* const side = dock ? dock_page() : nullptr;
    Engine* const engine = side ? engine_of(*side->tab) : nullptr;
    if (!engine)
        return false;
    std::shared_ptr<PagePicture const> now;
    if (engine->threaded) {
        std::lock_guard<std::mutex> const lock(engine->mutex);
        if (engine->pictures == dock->pictures_taken)
            return false;
        dock->pictures_taken = engine->pictures;
        now = engine->picture;
    } else {
        ask(*side->tab, paint_for_shell);
        if (!dock || engine->pictures == dock->pictures_taken)
            return false;
        dock->pictures_taken = engine->pictures;
        now = engine->picture;
    }
    dock->picture = now ? now->get() : nullptr;
    dirty.mark();
    return true;
}

bool Browser::Impl::dock_current() const
{
    Tab const* const tab = dock_tab();
    return tab && dock->picture && dock->picture->width() == tab->panel_room.width && dock->picture->height() == tab->panel_room.height;
}

bool Browser::Impl::tend_dock()
{
    if (engine_self || !dock)
        return false;
    SidePage* const side = dock_page();
    if (!side) {
        dock.reset();
        dirty.mark();
        return true;
    }
    // What it shows follows the tab in front: another page where the
    // extension named one for that tab, and none where it turned its
    // panel off there.
    if (std::shared_ptr<ext::Loaded const> const loaded = extensions->open(dock->extension)) {
        std::string const path = dock_path_of(*loaded);
        if (path.empty()) {
            close_dock();
            return true;
        }
        if (path != dock->path) {
            if (std::optional<net::Url> const url = extension_destination(*loaded, path)) {
                dock->path = path;
                tell_page(*side->tab, news::Open { url->serialize(), {} });
                dirty.mark();
                return true;
            }
        }
    }
    Tab& tab = *side->tab;
    Rect const page = dock_page_rect(layout_chrome());
    Rect const room { 0, 0, std::max(1, page.width), std::max(1, page.height) };
    bool did = false;
    if (room != tab.panel_room) {
        tab.panel_room = room;
        dock->turns = 0;
        tell_page(tab, news::Act { news::Act::What::Redraw });
        dirty.mark();
        did = true;
    }
    if (take_dock_picture())
        return true;
    if (dock && !dock_current())
        ++dock->turns;
    return did;
}

void Browser::Impl::paint_dock(ChromeLayout const& c)
{
    if (!dock || c.dock.is_empty())
        return;
    Theme const& t = theme;
    Rect const strip = dock_strip_rect(c);
    Rect const page = dock_page_rect(c);
    frame.fill_rect(c.dock, t.side_panel_border);
    frame.fill_rect(strip, t.side_panel_background);
    frame.fill_rect(page, t.side_panel_background);
    // The strip: the extension's picture, its name, and the cross.
    Rect const close = dock_close_rect(c);
    int left = strip.x + t.padding;
    int const size = std::min(t.tab_icon_size, std::max(1, strip.height - 2));
    if (dock->icon) {
        frame.draw_scaled(*dock->icon, Rect { left, strip.y + (strip.height - size) / 2, size, size });
        left += size + t.padding;
    }
    std::u32string title = decode_utf8(dock->title);
    float const room = static_cast<float>(std::max(0, close.x - t.padding - left));
    if (text_width(title, t.font_size) > room) {
        while (!title.empty() && text_width(title + U"\u2026", t.font_size) > room)
            title.pop_back();
        title += U"\u2026";
    }
    frame.set_clip(Rect { left, strip.y, std::max(0, close.x - left), strip.height });
    draw_text(frame, title, static_cast<float>(left), centered_baseline(strip, t.font_size), t.font_size, t.side_panel_text);
    frame.set_clip(std::nullopt);
    if (dock->close_hot)
        frame.fill_round_rect(close, t.button_corner_radius, dock->close_pressed ? t.button_active_background : t.button_hover_background);
    draw_icon(frame, Icon::Close, close, std::max(8, close.width / 2), t.side_panel_text);
    if (dock->picture) {
        frame.set_clip(page);
        frame.blit(*dock->picture, page.x, page.y);
        frame.set_clip(std::nullopt);
    }
}

bool Browser::Impl::dock_takes(KeyEvent const& key) const
{
    if (!dock || !dock->keys || !dock_tab() || key.alt)
        return false;
    if (!key.ctrl)
        return true;
    if (key.key != Key::Letter)
        return false;
    for (char32_t const editing : { U'A', U'C', U'V', U'X', U'Y', U'Z' }) {
        if (key.letter == editing)
            return true;
    }
    return false;
}

void Browser::Impl::dock_key(KeyEvent const& key)
{
    Tab* const tab = dock_tab();
    if (!tab)
        return;
    if (page_threads && key.ctrl && key.key == Key::Letter && key.letter == U'V') {
        // Ctrl+V: what is on the clipboard, read first, comes with it.
        with_clipboard([this, key](std::optional<platform::ClipboardContent> clip) {
            if (Tab* const its = dock_tab()) {
                news::KeyPressed told = key_told(key);
                told.pastes = true;
                told.clipboard = clipboard_shown(clip);
                tell_page(*its, told);
            }
        });
        return;
    }
    tell_page(*tab, key_told(key));
    dirty.mark();
}

void Browser::Impl::open_extension_button_menu(std::size_t index, int x, int y)
{
    if (index >= extension_buttons.size())
        return;
    std::string const id = extension_buttons[index].extension;
    std::optional<ext::Installed> const installed = extensions->find(id);
    std::shared_ptr<ext::Loaded const> const loaded = installed ? extensions->open(installed->id) : nullptr;
    std::vector<MenuItem> items;
    if (loaded && !dock_path_of(*loaded).empty()) {
        bool const open = dock && dock->extension == id;
        items.push_back(menu_item(open ? "Close side panel" : "Open side panel", {}, [this, index] { toggle_dock(index); }));
        items.push_back({});
    }
    items.push_back(menu_item("Manage add-ons", {}, [this] { open_own_page("about:addons"); }));
    open_menu(std::move(items), x + 1, y + 1);
}

void Browser::Impl::panel_key(KeyEvent const& key)
{
    Tab* const tab = panel_tab();
    if (!tab)
        return;
    // (What its extension asks the reader is answered with it open.)
    if (question_takes(key))
        return;
    if (key.key == Key::Escape) {
        close_panel();
        return;
    }
    if (page_threads && key.ctrl && key.key == Key::Letter && key.letter == U'V') {
        // Ctrl+V: what is on the clipboard, read first, comes with it.
        with_clipboard([this, key](std::optional<platform::ClipboardContent> clip) {
            if (Tab* const its = panel_tab()) {
                news::KeyPressed told = key_told(key);
                told.pastes = true;
                told.clipboard = clipboard_shown(clip);
                tell_page(*its, told);
            }
        });
        return;
    }
    tell_page(*tab, key_told(key));
    dirty.mark();
}

ext::ApiAnswer Browser::Impl::extension_button_call(ext::Installed const& installed, ext::Loaded const& loaded, std::string const& method,
    JsonValue const& args)
{
    ext::ApiAnswer answer;
    auto const found = std::find_if(extension_buttons.begin(), extension_buttons.end(),
        [&](ExtensionButton const& one) { return one.extension == installed.id; });
    if (found == extension_buttons.end()) {
        answer.error = "The extension has no button: its manifest names no action.";
        return answer;
    }
    ExtensionButton& button = *found;
    JsonValue const* const details = args.get("details");
    JsonValue const* const named = details ? details->get("tabId") : nullptr;
    std::uint64_t const tab = named && named->is_number() && named->as_number() > 0 ? static_cast<std::uint64_t>(named->as_number()) : 0;
    ExtensionButton::Said& said = tab != 0 ? button.in_tab[tab] : button.everywhere;
    std::uint64_t const asked_of = tab != 0 ? tab : front_tab_for_extensions();
    auto const text = [&](std::string_view key) -> std::optional<std::string> {
        JsonValue const* const value = details ? details->get(key) : nullptr;
        if (value && value->is_string())
            return value->as_string();
        return std::nullopt;
    };
    if (method == "action.setTitle") {
        said.title = text("title"); // none given: back to what it was
    } else if (method == "action.getTitle") {
        answer.json = ext::json_quoted(button.title_for(asked_of));
    } else if (method == "action.setBadgeText") {
        said.badge = text("text");
    } else if (method == "action.getBadgeText") {
        answer.json = ext::json_quoted(button.badge_for(asked_of));
    } else if (method == "action.setPopup") {
        said.popup = text("popup");
    } else if (method == "action.getPopup") {
        std::string const popup = button.popup_for(asked_of);
        std::optional<net::Url> const url = popup.empty() ? std::nullopt : extension_destination(loaded, popup);
        answer.json = ext::json_quoted(url ? url->serialize() : std::string());
    } else if (method == "action.setBadgeBackgroundColor") {
        JsonValue const* const color = details ? details->get("color") : nullptr;
        if (color && color->is_string()) {
            if (std::optional<Color> const parsed = css::parse_color_text(color->as_string()))
                button.badge_color = *parsed;
        } else if (color && color->is_array() && color->as_array().size() >= 3) {
            auto const part = [&](std::size_t at, int otherwise) {
                return at < color->as_array().size() && color->as_array()[at].is_number()
                    ? static_cast<std::uint8_t>(std::clamp(color->as_array()[at].as_number(), 0.0, 255.0))
                    : static_cast<std::uint8_t>(otherwise);
            };
            button.badge_color = Color { part(0, 0), part(1, 0), part(2, 0), part(3, 255) };
        }
    } else if (method == "action.getBadgeBackgroundColor") {
        answer.json = "[" + std::to_string(button.badge_color.r) + "," + std::to_string(button.badge_color.g) + ","
            + std::to_string(button.badge_color.b) + "," + std::to_string(button.badge_color.a) + "]";
    } else if (method == "action.setBadgeTextColor") {
        // (The badge's words are drawn in white on its color.)
    } else if (method == "action.setIcon") {
        // A path, or paths by size; a picture handed over as pixels is
        // not taken yet, and the button keeps the one it has.
        JsonValue const* const path = details ? details->get("path") : nullptr;
        std::string chosen;
        if (path && path->is_string()) {
            chosen = path->as_string();
        } else if (path && path->is_object()) {
            ext::IconSet sizes;
            for (JsonValue::Member const& member : path->as_object()) {
                if (member.second.is_string())
                    sizes[std::atoi(member.first.c_str())] = member.second.as_string();
            }
            chosen = ext::pick_icon(sizes, 32);
        }
        if (!chosen.empty()) {
            if (std::shared_ptr<Bitmap const> picture = extension_picture(loaded, chosen))
                button.icon = std::move(picture);
        }
    } else if (method == "action.enable" || method == "action.disable") {
        said.enabled = method == "action.enable";
    } else if (method == "action.isEnabled") {
        answer.json = button.enabled_for(asked_of) ? "true" : "false";
    } else if (method == "action.openPopup") {
        press_extension_button(static_cast<std::size_t>(found - extension_buttons.begin()));
    } else {
        answer.error = method + " is not supported yet.";
    }
    dirty.mark();
    return answer;
}

bool Browser::Impl::tick_side_pages()
{
    if (in_side_pages)
        return false;
    for (SidePage& side : side_pages) {
        Engine* const engine = side.tab->engine.get();
        if (!engine || engine->threaded || !engine->browser->has_pending_load())
            continue;
        in_side_pages = true;
        ask(*side.tab, [](Browser& page) { page.tick(); });
        in_side_pages = false;
        return true;
    }
    return false;
}

bool Browser::Impl::run_side_pages()
{
    if (in_side_pages)
        return false;
    bool ran = false;
    in_side_pages = true;
    for (SidePage& side : side_pages) {
        Engine* const engine = side.tab->engine.get();
        if (engine && !engine->threaded)
            ask(*side.tab, [&ran](Browser& page) { ran = page.run_scripts() || ran; });
    }
    in_side_pages = false;
    return ran;
}

bool Browser::Impl::pump_side_pages()
{
    if (in_side_pages)
        return false;
    tick_side_pages();
    run_side_pages();
    return true;
}

std::optional<double> Browser::Impl::next_side_timer_ms() const
{
    std::optional<double> due;
    for (SidePage const& side : side_pages) {
        Engine const* const engine = side.tab->engine.get();
        if (!engine || engine->threaded)
            continue;
        if (std::optional<double> const its = engine->browser->next_timer_ms(); its && (!due || *its < *due))
            due = its;
    }
    return due;
}

bool Browser::Impl::side_pages_busy() const
{
    return std::any_of(side_pages.begin(), side_pages.end(), [](SidePage const& side) {
        Engine const* const engine = side.tab->engine.get();
        if (!engine)
            return false;
        return !engine->requests.empty() || (engine->threaded ? side.tab->page_loading : engine->browser->has_pending_load());
    });
}

bool Browser::Impl::hand_extension_events(Tab& tab)
{
    if (!tab.realm)
        return false;
    // The page's own part, and the extensions' scripts in its documents,
    // each in its world: what was said to them in the order it was said.
    bool handed = false;
    std::uint64_t const last = extensions->bus().last_event();
    while (tab.realm) { // (an event may send the page elsewhere, and its parts with it)
        std::vector<std::uint64_t> ids;
        if (tab.extension_member)
            ids.push_back(tab.extension_member->id);
        for (Tab::ContentWorld const& one : tab.content_worlds) {
            if (one.member)
                ids.push_back(one.member->id);
        }
        std::optional<std::pair<std::uint64_t, std::string>> const event = extensions->bus().take_first(ids, last);
        if (!event)
            break;
        handed = true;
        if (std::shared_ptr<ExtensionMember> const member = tab.extension_member; member && member->id == event->first) {
            tab.realm->extension_event(event->second);
            continue;
        }
        auto const world = std::find_if(tab.content_worlds.begin(), tab.content_worlds.end(),
            [&](Tab::ContentWorld const& one) { return one.member && one.member->id == event->first; });
        if (world != tab.content_worlds.end()) {
            std::shared_ptr<ExtensionMember> const member = world->member;
            world->world->extension_event(event->second);
        }
    }
    return handed;
}

std::uint64_t Browser::Impl::front_tab_for_extensions()
{
    if (tabs.empty() || active >= tabs.size())
        return 0;
    return tab_id(tabs[active]);
}

std::string Browser::Impl::cookie_store_of(Tab const& tab, bool firefox) const
{
    ext::CookieStoreRef store;
    store.private_tabs = is_private(tab.container);
    if (Browser::Container const* const container = store.private_tabs ? nullptr : container_named(tab.container))
        store.container = container->id;
    return ext::cookie_store_id(firefox, store);
}

}
