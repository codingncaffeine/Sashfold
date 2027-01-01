#include "ui/BrowserImpl.h"

#include "core/Base64.h"

namespace sashfold::ui {

std::string Browser::Impl::download_when(std::int64_t at, std::int64_t now) const
{
    WallTime const then = local_time(at);
    WallTime const today = local_time(now);
    WallTime const yesterday = local_time(now - 24 * 60 * 60);
    auto const same = [&then](WallTime const& other) { return then.year == other.year && then.month == other.month && then.day == other.day; };
    std::string const day = same(today) ? std::string("Today") : same(yesterday) ? std::string("Yesterday")
                                                                                  : history_day_words(then.year, then.month, then.day, then.weekday);
    return day + ", " + history_time_words(then.hour, then.minute);
}

std::string Browser::Impl::addons_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page)
{
    AddonsRequest const request = addons_request_of(url.query);
    AddonsPageContent content;
    if (request.acts() && own_page) {
        if (request.choose_file || request.choose_folder) {
            // The system's file chooser, the shell's to open; its answer
            // comes back as the address that names what was chosen.
            platform::FileChoice choice;
            choice.title = request.choose_folder ? "Choose an extension's folder" : "Choose an extension";
            choice.directory = request.choose_folder;
            if (!request.choose_folder)
                choice.filters.push_back(platform::FileFilter { "Extensions", { "*.xpi", "*.crx", "*.zip" },
                    { "application/x-xpinstall", "application/x-chrome-extension", "application/zip" } });
            std::string const answer_to = addons_install_address({});
            if (engine_self)
                ask_shell([choice, answer_to](Impl& shell, std::size_t at) { shell.open_file_chooser(at, nullptr, choice, answer_to); });
            else
                open_file_chooser(tab_index, nullptr, std::move(choice), answer_to);
        } else if (request.install && !request.sure) {
            // Looked at first: the reader is shown what it is and what
            // it asks for, and adds it from there.
            std::vector<std::string> problems;
            content.offer = extensions->offer(*request.install, &problems);
            if (!content.offer) {
                content.notice = "That cannot be installed.";
                content.details = std::move(problems);
            }
        } else if (request.from) {
            content.offer = offer_from_store(*request.from, tab_index, content);
        } else if (request.accept) {
            std::optional<ext::Offer> const offer = extensions->offered(*request.accept);
            std::vector<std::string> problems;
            std::optional<std::string> const id = extensions->accept(*request.accept, unix_now(), &problems);
            std::optional<ext::Installed> const installed = id ? extensions->find(*id) : std::nullopt;
            if (installed) {
                content.notice = (offer && !offer->installed_version.empty() && offer->installed_version != installed->version ? "Updated " : "Installed ")
                    + installed->name + " " + installed->version + ".";
                if (!offer || offer->installed_version.empty())
                    ask_of_shell([id = installed->id](Impl& shell, std::size_t) { shell.dock_at_install(id); });
            } else {
                content.notice = "That was not installed.";
                content.details = std::move(problems);
            }
        } else if (request.decline) {
            extensions->decline(*request.decline);
        } else if (request.install) {
            // Without the asking: a developer's folder read again, and a
            // harness's own installs.
            std::vector<std::string> problems;
            std::optional<ext::Installed> const earlier_by_path = [&]() -> std::optional<ext::Installed> {
                // (The same folder, however its path is written.)
                std::error_code error;
                for (ext::Installed const& one : extensions->list()) {
                    if (one.path == *request.install || std::filesystem::equivalent(one.path, *request.install, error))
                        return one;
                }
                return std::nullopt;
            }();
            std::optional<std::string> const id = extensions->install(*request.install, unix_now(), &problems);
            std::optional<ext::Installed> const installed = id ? extensions->find(*id) : std::nullopt;
            if (installed) {
                content.notice = (earlier_by_path ? "Reloaded " : "Installed ") + installed->name + " " + installed->version + ".";
                if (!earlier_by_path)
                    ask_of_shell([id = installed->id](Impl& shell, std::size_t) { shell.dock_at_install(id); });
            } else {
                content.notice = "That was not installed.";
                content.details = std::move(problems);
            }
        } else if (request.on || request.off) {
            std::string const& id = request.on ? *request.on : *request.off;
            std::optional<ext::Installed> const one = extensions->find(id);
            if (one && extensions->set_enabled(id, request.on.has_value()))
                content.notice = (request.on ? "Turned on " : "Turned off ") + one->name + ".";
            else
                content.notice = "That extension is no longer installed.";
        } else if (request.private_on || request.private_off) {
            std::string const& id = request.private_on ? *request.private_on : *request.private_off;
            std::optional<ext::Installed> const one = extensions->find(id);
            if (!one)
                content.notice = "That extension is no longer installed.";
            else if (extensions->set_private_allowed(id, request.private_on.has_value()))
                content.notice = one->name + (request.private_on ? " now works in private tabs too." : " is kept out of private tabs.");
            else
                content.notice = one->name + " does not work in private tabs: its maker rules them out.";
        } else if (request.take_back) {
            std::optional<ext::Installed> const one = extensions->find(*request.take_back);
            if (!one)
                content.notice = "That extension is no longer installed.";
            else if (extensions->revoke(one->id, one->granted))
                content.notice = one->name + " is back to the permissions you added it with.";
        } else if (request.remove) {
            std::optional<ext::Installed> const one = extensions->find(*request.remove);
            if (!one) {
                content.notice = "That extension is no longer installed.";
            } else if (!request.sure) {
                content.removing = one;
            } else if (extensions->remove(*request.remove)) {
                content.notice = "Removed " + one->name + ".";
            }
        }
    }
    // An offer made elsewhere — a package the reader downloaded — is
    // shown whoever sent the tab here: showing it adds nothing.
    if (request.offer && !content.offer) {
        content.offer = extensions->offered(*request.offer);
        if (!content.offer)
            content.notice = "That offer is no longer there: choose the extension again.";
    }
    if (request.acts()) {
        if (std::optional<net::Url> const view = net::parse_url("about:addons")) {
            entry.url = *view;
            entry.final_url = *view;
        }
    }
    content.extensions = extensions->list();
    for (ext::Installed const& one : content.extensions) {
        std::shared_ptr<ext::Loaded const> const loaded = extensions->open(one.id);
        std::string const icon = loaded ? ext::pick_icon(loaded->manifest.icons, 64) : std::string();
        std::optional<std::vector<std::uint8_t>> const bytes = icon.empty() ? std::nullopt : loaded->package.read(icon, 256u << 10);
        if (!bytes || bytes->empty())
            continue;
        bool const drawn = icon.ends_with(".svg");
        content.icons[one.id] = std::string(drawn ? "data:image/svg+xml;base64," : "data:image/png;base64,") + base64_encode(*bytes);
    }
    return addons_page(content);
}

std::optional<ext::Offer> Browser::Impl::offer_from_store(std::string const& pasted, std::size_t tab_index, AddonsPageContent& content)
{
    ext::StoreAddress const where = ext::parse_store_address(pasted);
    std::string const container = tab_index < tabs.size() ? tabs[tab_index].container : std::string();
    auto const fetched = [&](std::string const& from) -> std::optional<net::FetchResponse> {
        std::optional<net::Url> const url = net::parse_url(from);
        if (!url) {
            content.details.push_back("Not an address: " + from);
            return std::nullopt;
        }
        net::FetchResult result = loader.load(*url, "", true, container);
        if (!result.response) {
            content.details.push_back(result.error);
            return std::nullopt;
        }
        if (result.response->status != 200 && result.response->status != 0) {
            content.details.push_back(url->host + " answered " + std::to_string(result.response->status));
            return std::nullopt;
        }
        return std::move(*result.response);
    };
    std::vector<std::uint8_t> package;
    std::string named;
    if (where.kind == ext::StoreAddress::Kind::Firefox) {
        std::string asked = extensions->catalog();
        if (std::size_t const slot = asked.find("%s"); slot != std::string::npos)
            asked.replace(slot, 2, where.name);
        std::optional<net::FetchResponse> const answer = fetched(asked);
        std::optional<ext::CatalogEntry> const listed = answer
            ? ext::parse_catalog_entry(std::string_view(reinterpret_cast<char const*>(answer->body.data()), answer->body.size()), answer->final_url)
            : std::nullopt;
        if (!listed) {
            content.notice = "That add-on could not be found at addons.mozilla.org.";
            return std::nullopt;
        }
        if (listed->type == "statictheme") {
            content.notice = "That is a theme: it is put on from the themes page.";
            return std::nullopt;
        }
        std::optional<net::FetchResponse> file = fetched(listed->package_url);
        if (!file) {
            content.notice = "Its package could not be fetched.";
            return std::nullopt;
        }
        if (!listed->sha256.empty() && ext::sha256_hex(file->body) != listed->sha256) {
            content.notice = "What arrived is not the package the store lists: its hash is another. Nothing was installed.";
            return std::nullopt;
        }
        package = std::move(file->body);
        named = where.name + ".xpi";
    } else if (where.kind == ext::StoreAddress::Kind::Chrome) {
        std::string const packages = extensions->chrome_packages();
        std::optional<net::FetchResponse> file = fetched(packages.empty() ? chrome_crx_url(where.name) : packages + where.name + ".crx");
        if (!file || file->body.empty()) {
            content.notice = "That extension could not be fetched from the Chrome Web Store.";
            return std::nullopt;
        }
        package = std::move(file->body);
        named = where.name + ".crx";
    } else {
        content.notice = "That is not an add-on's address at addons.mozilla.org or the Chrome Web Store.";
        return std::nullopt;
    }
    std::vector<std::string> problems;
    std::optional<ext::Offer> offer = extensions->offer_archive(std::move(package), named, &problems);
    if (!offer) {
        content.notice = "That cannot be installed.";
        content.details = std::move(problems);
        return std::nullopt;
    }
    // A Chrome package is the one that was asked for only if its
    // signature names the id in the address.
    if (where.kind == ext::StoreAddress::Kind::Chrome && offer->entry.id != where.name) {
        extensions->decline(offer->token);
        content.notice = "What arrived is signed as another extension than the one asked for. Nothing was installed.";
        return std::nullopt;
    }
    return offer;
}

std::string Browser::Impl::downloads_document(net::Url const& url, HistoryEntry& entry, std::size_t tab_index, bool own_page)
{
    DownloadsRequest request = downloads_request_of(url.query);
    bool const asked = request.acts();
    DownloadsPageContent content;
    // What is said of a download that will go on changing by itself —
    // held up, gone on with, given up, asked for again — is said still
    // when the list draws itself again a moment later for that.
    bool lasting = false;
    if (asked && own_page) {
        auto const found = [this](std::optional<std::uint64_t> const& id) { return id ? download_list->find(*id) : std::nullopt; };
        if (std::optional<DownloadEntry> const one = found(request.open)) {
            content.notice = open_download(*one, platform::OpenAs::File);
        } else if (std::optional<DownloadEntry> const shown = found(request.show)) {
            content.notice = open_download(*shown, platform::OpenAs::InFolder);
        } else if (std::optional<DownloadEntry> const again = found(request.again)) {
            // A second copy, the manager's to fetch: the tab stays here.
            std::optional<net::Url> const where = net::parse_url(again->url);
            std::string const container = tab_index < tabs.size() ? tabs[tab_index].container : std::string();
            download_asked = where ? download_manager->start(*where, again->referrer, container) : 0;
            lasting = true;
            content.notice = download_asked != 0 ? "Downloading " + again->file_name + " again."
                                                 : again->file_name + " cannot be downloaded again from here.";
        } else if (std::optional<DownloadEntry> const held = found(request.pause)) {
            lasting = true;
            content.notice = download_manager->pause(held->id) ? "Paused " + held->file_name + "." : held->file_name + " is not on its way.";
        } else if (std::optional<DownloadEntry> const on = found(request.resume)) {
            lasting = true;
            if (download_manager->resume(on->id)) {
                download_asked = on->id;
                content.notice = (on->state == DownloadState::Paused ? "Going on with " : "Trying ") + on->file_name
                    + (on->state == DownloadState::Paused ? "." : " again.");
            } else {
                content.notice = on->file_name + " cannot be gone on with.";
            }
        } else if (std::optional<DownloadEntry> const next = found(request.now)) {
            content.notice = download_manager->resume(next->id, true) ? "Downloading " + next->file_name + "." : next->file_name + " is not waiting.";
        } else if (request.pause_all || request.resume_all || request.retry_failed) {
            std::size_t const count = request.pause_all ? download_manager->pause_all()
                : request.resume_all                    ? download_manager->resume_all()
                                                        : download_manager->retry_failed();
            content.notice = std::string(request.pause_all ? "Paused " : request.resume_all ? "Going on with " : "Trying again: ")
                + std::to_string(count) + (count == 1 ? " download." : " downloads.");
        } else if (std::optional<DownloadEntry> const given_up = found(request.cancel)) {
            lasting = true;
            content.notice = download_manager->cancel(given_up->id) ? "Canceled " + given_up->file_name + ". What had arrived of it was deleted."
                                                                    : given_up->file_name + " is not on its way.";
        } else if (std::optional<DownloadEntry> const gone = found(request.remove)) {
            download_manager->remove(gone->id);
            content.notice = gone->state == DownloadState::Done ? "Took " + gone->file_name + " off the list. Its file was left where it is."
                                                                : "Took " + gone->file_name + " off the list.";
        } else if (request.clear) {
            std::size_t const cleared = download_list->clear(0, std::numeric_limits<std::int64_t>::max());
            content.notice = "Cleared the list: " + std::to_string(cleared) + (cleared == 1 ? " download" : " downloads")
                + ". The files were left where they are.";
        } else {
            content.notice = "That download is no longer on the list.";
        }
    }
    if (asked) {
        if (std::optional<net::Url> const view = net::parse_url(downloads_view_address(request))) {
            entry.url = *view;
            entry.final_url = *view;
        }
    }
    // How far the list had changed when this drawing began to read it:
    // anything that changes it from here on, on another thread, asks
    // for the page to be drawn again.
    std::uint64_t const list_read_at = download_list->changes();
    // The download this page asked for last has ended: said once, and
    // before anything it is only saying again.
    if (content.notice.empty() && download_asked != 0) {
        std::optional<DownloadEntry> const asked_for = download_list->find(download_asked);
        if (!asked_for || asked_for->state == DownloadState::Canceled) {
            download_asked = 0;
        } else if (asked_for->state == DownloadState::Done) {
            content.notice = "Downloaded " + asked_for->file_name + " (" + download_size_words(asked_for->bytes) + ").";
            download_asked = 0;
            downloads_notice.clear();
            lasting = true;
        } else if (asked_for->state == DownloadState::Failed) {
            content.notice = asked_for->file_name + " could not be downloaded: " + asked_for->error;
            download_asked = 0;
            downloads_notice.clear();
            lasting = true;
        }
    }
    if (content.notice.empty()) {
        content.notice = std::exchange(downloads_notice, std::string());
        lasting = lasting || !content.notice.empty();
    }
    downloads_notice.clear();
    if (!content.notice.empty() && lasting) {
        downloads_said = content.notice;
        downloads_said_at = std::chrono::steady_clock::now();
    } else {
        downloads_said.clear();
    }
    // The list looked at is its news seen — by the window, which keeps
    // what the button says. A list drawn in a tab behind the one in
    // front has not been looked at.
    if (engine_self)
        ask_shell([](Impl& shell, std::size_t tab) {
            if (tab != shell.active)
                return;
            shell.downloads_looked_at();
            shell.dirty.mark();
        });
    else if (tab_index == active)
        downloads_looked_at();
    if (tab_index < tabs.size()) {
        tabs[tab_index].downloads_drawn = list_read_at;
        // A download this page asked for that had ended before the page
        // could say so (a small file is whole before the list is drawn):
        // the page counts as not drawn yet, and its next drawing says it.
        if (download_asked != 0) {
            std::optional<DownloadEntry> const asked_for = download_list->find(download_asked);
            if (!asked_for || asked_for->state == DownloadState::Done || asked_for->state == DownloadState::Failed
                || asked_for->state == DownloadState::Canceled)
                tabs[tab_index].downloads_drawn = list_read_at - 1;
        }
    }
    std::int64_t const now = unix_now();
    content.view = request;
    content.kept = download_list->size();
    content.folder = downloads_directory;
    for (DownloadEntry& listed : download_list->entries(request.search)) {
        std::error_code probe;
        bool const there = !listed.path.empty() && std::filesystem::exists(listed.path, probe);
        content.rows.push_back(DownloadRow { std::move(listed), {}, there, 0 });
        content.rows.back().when = download_when(content.rows.back().entry.time, now);
        if (content.rows.back().entry.state == DownloadState::Downloading)
            content.rows.back().speed = download_manager->speed(content.rows.back().entry.id);
    }
    if (tab_index < tabs.size())
        tabs[tab_index].downloads_progress_drawn = download_list->progress();
    refresh_hover();
    dirty.mark();
    return downloads_page(content);
}

bool Browser::Impl::downloads_progress_due() const
{
    return download_list->progress() != downloads_progress_refreshed
        && std::chrono::steady_clock::now() - downloads_progress_at >= std::chrono::milliseconds(downloads_refresh_ms.load());
}

bool Browser::Impl::shows_downloads(Tab const& tab)
{
    HistoryEntry const* const entry = tab.current();
    return entry && entry->url.scheme == "about" && entry->url.serialize_path() == "downloads";
}

void Browser::Impl::refresh_downloads_pages()
{
    std::uint64_t const changes = download_list->changes();
    std::uint64_t const progress = download_list->progress();
    bool const changed = changes != downloads_refreshed;
    bool const moved = downloads_progress_due();
    if (!changed && !moved)
        return;
    downloads_refreshed = changes;
    if (moved) {
        downloads_progress_refreshed = progress;
        downloads_progress_at = std::chrono::steady_clock::now();
    }
    for (std::size_t i = 0; i < tabs.size(); ++i) {
        Tab& tab = tabs[i];
        if (pages_in_engines) {
            // The page's engine draws its own list again; and one whose
            // navigation may just have become a download is woken to
            // see that it has.
            if (tab.engine && shows_downloads(tab))
                ask(tab, [](Browser& page) { page.m_impl->refresh_downloads_pages(); });
            else if (tab.engine && changed && tab.navigating)
                ask(tab, [](Browser& page) { page.m_impl->dirty.mark(); });
            continue;
        }
        if (!shows_downloads(tab))
            continue;
        bool const in_front = engine_self ? page_shown : i == active;
        bool const stale = tab.downloads_drawn != changes || (in_front && tab.downloads_progress_drawn != progress);
        if (!stale || tab.navigating || std::any_of(pending.begin(), pending.end(), [i](Pending const& load) { return load.tab == i; }))
            continue;
        // (What it said a moment ago, it says still.)
        if (downloads_notice.empty() && !downloads_said.empty()
            && std::chrono::steady_clock::now() - downloads_said_at < std::chrono::seconds(6))
            downloads_notice = downloads_said;
        if (std::optional<net::Url> const view = net::parse_url(downloads_view_address(downloads_request_of(tab.current()->url.query))))
            queue(i, *view, Mode::Replace);
    }
}

bool Browser::Impl::downloads_pages_stale() const
{
    if (engine_self)
        return false;
    if (download_list->changes() != downloads_refreshed)
        return true;
    return active < tabs.size() && shows_downloads(tabs[active]) && downloads_progress_due();
}

int Browser::Impl::downloads_fraction_drawn() const
{
    // (Asked at every turn of the window's loop: the list is not copied for it.)
    DownloadList::Amount const amount = download_list->amount_downloading();
    return amount.total.value_or(0) == 0 ? -1 : static_cast<int>(amount.arrived * 16 / *amount.total);
}

void Browser::Impl::downloads_looked_at()
{
    downloads_seen = download_list->additions();
    if (!downloads_panel_taken)
        close_downloads_panel(); // the whole list is there, and the panel lies over its buttons
}

void Browser::Impl::see_downloads_in_front()
{
    HistoryEntry const* const entry = active < tabs.size() ? tabs[active].current() : nullptr;
    if (engine_self || !entry || entry->url.scheme != "about" || entry->url.serialize_path() != "downloads")
        return;
    downloads_looked_at();
}

void Browser::Impl::tell_download_bar()
{
    DownloadsAtFoot& foot = at_foot;
    double const now = script_now();
    std::uint64_t const progress = download_list->progress();
    if (foot.progress != progress || foot.changes != download_list->changes())
        foot.arrived_at = now;
    foot.changes = download_list->changes();
    foot.progress = progress;
    foot.told_at = now;
    std::size_t coming = 0;
    std::size_t done = 0;
    std::size_t held = 0;
    std::size_t failed = 0;
    std::uint64_t arrived = 0;
    std::uint64_t total = 0;
    double speed = 0;
    bool known = true;
    std::string name; // of the one the words are of
    std::string one_says;
    std::set<std::uint64_t> still_listed;
    for (DownloadEntry& entry : download_list->entries()) {
        bool const on_its_way = entry.state == DownloadState::Downloading || entry.state == DownloadState::Waiting;
        if ((!on_its_way && !foot.files.contains(entry.id)) || entry.state == DownloadState::Canceled)
            continue;
        still_listed.insert(entry.id);
        coming += on_its_way;
        done += entry.state == DownloadState::Done;
        held += entry.state == DownloadState::Paused;
        failed += entry.state == DownloadState::Failed;
        known = known && (entry.total != 0 || entry.state == DownloadState::Done || entry.state == DownloadState::Failed);
        arrived += entry.bytes;
        total += std::max(entry.total, entry.bytes);
        DownloadsPanelRow row;
        row.download.speed = entry.state == DownloadState::Downloading ? download_manager->speed(entry.id) : 0;
        speed += row.download.speed;
        if (name.empty() || entry.state == DownloadState::Downloading) {
            name = entry.file_name;
            row.download.entry = std::move(entry);
            one_says = download_status_words(row);
        }
    }
    foot.files = std::move(still_listed);
    if (foot.files.empty()) {
        foot.up = false; // given up, every one
        return;
    }
    // One that is paused stays where it is until the reader comes back to it.
    if (held > 0)
        foot.until = now + foot_stays_ms;
    foot.state.haste = DownloadBar::haste_of(speed);
    std::string const many = std::to_string(foot.files.size()) + " files";
    bool const one = foot.files.size() == 1;
    using Mood = DownloadBar::Mood;
    foot.state.fraction = !known || total == 0 ? -1.0f : static_cast<float>(static_cast<double>(arrived) / static_cast<double>(total));
    constexpr std::string_view dot = " \xC2\xB7 ";
    if (coming > 0) {
        foot.state.mood = now - foot.arrived_at >= foot_stalled_ms ? Mood::Stalled : Mood::Moving;
        foot.until = now + foot_stays_ms;
        if (one) {
            foot.words = name + std::string(dot) + one_says;
        } else {
            foot.words = many + std::string(dot) + download_size_words(arrived) + (known ? " of " + download_size_words(total) : std::string());
            if (speed >= 1) {
                foot.words += std::string(dot) + download_size_words(static_cast<std::uint64_t>(speed)) + "/s";
                if (std::string const left = known && total > arrived ? download_time_left(total - arrived, speed) : std::string(); !left.empty())
                    foot.words += std::string(dot) + left;
            }
        }
    } else if (held > 0) {
        foot.state.mood = Mood::Paused;
        foot.words = one ? name + std::string(dot) + one_says : many + std::string(dot) + "Paused";
    } else if (failed > 0) {
        foot.state.mood = Mood::Failed;
        foot.words = one ? name + std::string(dot) + one_says : std::to_string(failed) + " of " + many + " could not be downloaded";
    } else {
        foot.state.mood = Mood::Finished;
        foot.state.fraction = 1;
        foot.words = (one ? name : std::to_string(done) + " files") + std::string(dot) + "Downloaded";
    }
}

std::string Browser::Impl::download_bars_folder() const
{
    return profile_folder.empty() ? std::string() : (std::filesystem::path(profile_folder) / "download-bars").string();
}

void Browser::Impl::use_download_bar()
{
    std::optional<DownloadBarLook> const& themes = base_theme.download_bar;
    bool const files = download_animation.starts_with(own_download_bar_prefix)
        || (download_animation == "theme" && themes && themes->has_pictures());
    if (bar_kit_coming.valid()) {
        bar_kit_again = true;
        return;
    }
    if (files)
        bar_kit_coming = std::async(std::launch::async, make_download_bar_kit, download_animation, themes, download_bars_folder());
    else
        bar_kit = make_download_bar_kit(download_animation, themes, {});
}

bool Browser::Impl::take_download_bar()
{
    // (A script's clock does not wait for a thread, so the script does.)
    if (!bar_kit_coming.valid() || (!clock && bar_kit_coming.wait_for(std::chrono::seconds(0)) != std::future_status::ready))
        return false;
    std::shared_ptr<DownloadBarKit> made = bar_kit_coming.get();
    if (std::exchange(bar_kit_again, false)) {
        use_download_bar();
        if (bar_kit_coming.valid())
            return false;
    } else {
        bar_kit = std::move(made);
    }
    if (downloads_panel)
        refresh_downloads_panel();
    return true;
}

void Browser::Impl::preview_download_bar(DownloadBarPreview const& preview)
{
    take_settings();
    use_download_bar();
    bool const real = at_foot.up && !bar_preview;
    if (preview.chosen) {
        // With the reader's own downloads there, paused ones too, a chosen
        // animation is seen on those, as they stand: a make-believe one in
        // their place looks like theirs running off.
        if (bar_preview && !bar_preview_over.empty())
            end_download_bar_preview();
        else if (real || (downloads_status_bar && download_list->downloading() > 0))
            dirty.mark();
        if (at_foot.up && !bar_preview)
            return;
    }
    if (real)
        bar_preview_over = at_foot.files;
    bar_preview = preview;
    bar_preview_from = -1;
}

void Browser::Impl::end_download_bar_preview()
{
    bar_preview.reset();
    DownloadsAtFoot& foot = at_foot;
    // What it stood in for is back as it was.
    foot.files = std::exchange(bar_preview_over, {});
    foot.up = !foot.files.empty();
    foot.bar.reset();
    if (foot.up) {
        foot.until = script_now() + foot_stays_ms;
        tell_download_bar();
    }
    refresh_hover();
    dirty.mark();
}

bool Browser::Impl::advance_download_bar_preview(double now)
{
    constexpr double plays_ms = 6000;
    DownloadsAtFoot& foot = at_foot;
    if (!window_visible || bar_kit_coming.valid())
        return false;
    bool const begins = bar_preview_from < 0;
    if (begins) {
        bar_preview_from = now;
        foot.up = true;
        foot.files.clear();
        foot.bar.reset();
        foot.until = now + (bar_preview->held ? 12000 : plays_ms + 3500);
        refresh_hover();
        dirty.mark();
    }
    if (now >= foot.until) {
        end_download_bar_preview();
        return true;
    }
    using Mood = DownloadBar::Mood;
    double const gone = now - bar_preview_from;
    std::string const said = foot.words + std::to_string(static_cast<int>(foot.state.fraction * 100));
    foot.state = bar_preview->held.value_or(gone < plays_ms ? DownloadBar::State { static_cast<float>(gone / plays_ms), Mood::Moving }
                                                            : DownloadBar::State { 1, Mood::Finished });
    foot.words = std::string("Preview \xC2\xB7 ")
        + (foot.state.mood == Mood::Finished       ? "Finished"
                : foot.state.mood == Mood::Failed  ? "Failed"
                : foot.state.mood == Mood::Paused  ? "Paused"
                : foot.state.mood == Mood::Stalled ? "Stalled"
                                                   : "Downloading");
    bool moved = false;
    if (bar_kit) {
        foot.bar.set_look(bar_kit->look);
        bar_kit->pictures.advance(now, download_bars_still());
        moved = std::exchange(foot.pictures_drawn, bar_kit->pictures.turns()) != bar_kit->pictures.turns();
    }
    moved |= foot.bar.advance(now, foot.state, download_bars_still());
    foot.words_dirty |= said != foot.words + std::to_string(static_cast<int>(foot.state.fraction * 100));
    foot.dirty |= moved;
    return moved || begins;
}

std::string Browser::Impl::download_bars_document(net::Url const& url, HistoryEntry& entry, bool own_page)
{
    DownloadBarsRequest const request = download_bars_request_of(url.query);
    DownloadBarsPageContent content;
    content.folder = download_bars_folder();
    std::string why_not;
    auto const choose = [&](std::string const& choice, std::string said) {
        if (settings_store->set_value("download-animation", choice, why_not)) {
            settings_changed();
            content.notice = std::move(said);
            return true;
        }
        content.notice = why_not;
        return false;
    };
    // (Asked from anywhere but this page, the address is only looked at.)
    if (own_page) {
        std::optional<DownloadBarPreview> preview = request.preview;
        if (request.use && choose(*request.use, "Saved.") && *request.use != "none")
            preview = DownloadBarPreview { std::nullopt, true };
        if (request.copy) {
            std::shared_ptr<DownloadBarKit> const kit = make_download_bar_kit(*request.copy, base_theme.download_bar, content.folder);
            std::string title = download_bar_title(*request.copy);
            if (*request.copy == "theme")
                title = "bar";
            if (std::optional<std::string> const made
                = write_own_download_bar(content.folder, title, kit->look, download_bar_colors_of(base_theme.accent), why_not)) {
                if (choose(std::string(own_download_bar_prefix) + *made, "Made " + *made + ".json in your folder. It is the one in use now."))
                    preview = DownloadBarPreview { std::nullopt, true };
            } else {
                content.notice = why_not;
            }
        }
        if (request.remove && request.sure) {
            if (settings().download_animation == std::string(own_download_bar_prefix) + *request.remove)
                choose("theme", {});
            content.notice = remove_own_download_bar(content.folder, *request.remove) ? "Deleted." : "That file could not be deleted.";
        } else {
            content.removing = request.remove;
        }
        if (request.folder) {
            std::error_code error;
            std::filesystem::create_directories(content.folder, error);
            content.notice = show_folder(content.folder, "download animations folder");
        }
        if (preview) {
            if (engine_self)
                ask_shell([told = *preview](Impl& shell, std::size_t) { shell.preview_download_bar(told); });
            else
                preview_download_bar(*preview);
        }
    }
    if (url.query) {
        if (std::optional<net::Url> const view = net::parse_url("about:download-bars")) {
            entry.url = *view;
            entry.final_url = *view;
        }
    }
    content.chosen = settings().download_animation;
    content.can_open_folder = static_cast<bool>(file_opener);
    content.still = css::page_preferences().reduced_motion;
    auto const row = [&](std::string choice, std::string title, std::string own_id = {}) {
        std::shared_ptr<DownloadBarKit> const kit = make_download_bar_kit(choice, base_theme.download_bar, content.folder);
        content.rows.push_back({ std::move(choice), std::move(title),
            download_bar_picture(*kit, base_theme.accent, base_theme.status_background, base_theme.address_background, base_theme.status_text),
            kit->problems, std::move(own_id) });
    };
    row("theme", base_theme.download_bar ? "From " + base_theme.name : "From the theme");
    for (BuiltinDownloadBar const& one : builtin_download_bars())
        row(std::string(one.id), std::string(one.title));
    content.rows.push_back({ "none", "None: a plain bar that only fills", {}, {}, {} });
    for (OwnDownloadBar const& one : own_download_bars(content.folder))
        row(std::string(own_download_bar_prefix) + one.id, one.title, one.id);
    return download_bars_page(content);
}

bool Browser::Impl::advance_download_bar()
{
    if (engine_self)
        return false;
    DownloadsAtFoot& foot = at_foot;
    double const now = script_now();
    if (take_download_bar())
        dirty.mark();
    // (A preview is the page's that asked for it, and goes when that is left
    // or a real download is on its way.)
    if (bar_preview) {
        Tab const* const front = active_tab();
        HistoryEntry const* const shown = front ? front->current() : nullptr;
        bool const there = shown && shown->url.scheme == "about" && shown->url.serialize_path() == "download-bars";
        if (!there || download_list->downloading() > 0) {
            end_download_bar_preview();
            return true;
        }
        return advance_download_bar_preview(now);
    }
    bool const wanted = downloads_status_bar && window_visible;
    if (!foot.up) {
        if (!wanted || download_list->downloading() == 0)
            return false;
        foot.up = true;
        foot.files.clear();
        foot.bar.reset();
        foot.arrived_at = now;
        use_download_bar(); // (its files may have been changed since)
        if (bar_kit)
            foot.bar.set_look(bar_kit->look);
        tell_download_bar();
        foot.bar.advance(now, foot.state, download_bars_still());
        refresh_hover();
        dirty.mark();
        return true;
    }
    bool told = false;
    if (download_list->changes() != foot.changes || now - foot.told_at >= foot_step_ms) {
        std::string const words = foot.words;
        tell_download_bar();
        int const part = static_cast<int>(foot.state.fraction * 100);
        told = words != foot.words || std::exchange(foot.percent, part) != part;
    }
    if (!wanted || !foot.up || now >= foot.until) {
        foot.up = false;
        refresh_hover();
        dirty.mark();
        return true;
    }
    bool other_picture = false;
    if (bar_kit) {
        foot.bar.set_look(bar_kit->look);
        bar_kit->pictures.advance(now, download_bars_still());
        other_picture = std::exchange(foot.pictures_drawn, bar_kit->pictures.turns()) != bar_kit->pictures.turns();
    }
    if (foot.bar.advance(now, foot.state, download_bars_still()) || told || other_picture) {
        foot.dirty = true;
        foot.words_dirty |= told;
        return true;
    }
    return false;
}

std::optional<double> Browser::Impl::next_download_bar_ms() const
{
    if (engine_self || !window_visible)
        return std::nullopt;
    if (bar_kit_coming.valid() || (bar_preview && !at_foot.up))
        return 1.0;
    if (!at_foot.up)
        return downloads_status_bar && download_list->downloading() > 0 ? std::optional(1.0) : std::nullopt;
    bool const plays = bar_kit && !download_bars_still() && bar_kit->pictures.any_moving();
    double const due = plays || at_foot.bar.moving(download_bars_still()) ? DownloadBar::step_ms : foot_step_ms;
    return std::clamp(at_foot.until - script_now(), 1.0, due);
}

void Browser::Impl::open_downloads_panel(bool by_reader)
{
    close_menus();
    downloads_panel = std::make_unique<DownloadsPanel>();
    if (!bar_kit)
        use_download_bar();
    downloads_panel_taken = by_reader;
    downloads_panel_until = script_now() + downloads_panel_stays_ms;
    if (by_reader)
        downloads_seen = download_list->additions();
    // (Whether the files are still there is found out on a thread of the
    // manager's; the rows are drawn again when that is known.)
    download_manager->look_for_files(downloads_panel_rows);
    refresh_downloads_panel();
    dirty.mark();
}

void Browser::Impl::close_downloads_panel()
{
    if (!downloads_panel)
        return;
    downloads_panel.reset();
    downloads_panel_taken = false;
    dirty.mark();
}

bool Browser::Impl::refresh_downloads_panel()
{
    if (!downloads_panel)
        return false;
    // (Read before the list is: what changes meanwhile is drawn next time.)
    downloads_panel_changes = download_list->changes();
    downloads_panel_progress = download_list->progress();
    downloads_panel_drawn_at = script_now();
    std::int64_t const now = unix_now();
    std::vector<DownloadsPanelRow> rows;
    for (DownloadEntry& entry : downloads_for_panel(download_list->entries())) {
        DownloadsPanelRow row;
        row.opens_when_done = open_when_done.contains(entry.id);
        row.download.there = !entry.missing;
        row.download.speed = entry.state == DownloadState::Downloading ? download_manager->speed(entry.id) : 0;
        row.download.when = download_when(entry.time, now);
        row.download.entry = std::move(entry);
        rows.push_back(std::move(row));
    }
    downloads_panel->animate(download_animation == "none" ? nullptr : bar_kit);
    return downloads_panel->show(std::move(rows));
}

bool Browser::Impl::downloads_panel_placed()
{
    if (!downloads_panel)
        return false;
    ChromeLayout const c = layout_chrome();
    if (c.downloads_button.is_empty()) {
        close_downloads_panel();
        return false;
    }
    int const wide = static_cast<int>(std::lround(static_cast<float>(DownloadsPanel::width) * scale));
    int const edge = static_cast<int>(std::lround(8 * scale));
    Rect const under { c.downloads_button.right() - wide, c.downloads_button.y, wide, c.downloads_button.height };
    downloads_panel->place(under, Rect { edge, 0, std::max(1, width - 2 * edge), height }, chooser_look());
    return true;
}

void Browser::Impl::downloads_panel_acted()
{
    using Act = DownloadsPanel::Act;
    dirty.mark();
    if (std::optional<DownloadsPanel::Asked> const asked = downloads_panel->take_asked()) {
        std::optional<DownloadEntry> const one = asked->id != 0 ? download_list->find(asked->id) : std::nullopt;
        auto const say = [this](std::string words) {
            if (Tab* const tab = active_tab())
                say_status(*tab, std::move(words));
        };
        switch (asked->act) {
        case Act::ShowAll:
            close_downloads_panel();
            open_own_page("about:downloads");
            return;
        case Act::PauseAll: download_manager->pause_all(); break;
        case Act::ResumeAll: download_manager->resume_all(); break;
        case Act::ClearAll: download_list->clear(0, std::numeric_limits<std::int64_t>::max()); break;
        case Act::Open:
        case Act::Folder:
            close_downloads_panel();
            if (one)
                say(open_download(*one, asked->act == Act::Open ? platform::OpenAs::File : platform::OpenAs::InFolder));
            return;
        case Act::Later:
            if (!open_when_done.erase(asked->id))
                open_when_done.insert(asked->id);
            break;
        case Act::Pause: download_manager->pause(asked->id); break;
        case Act::Resume: download_manager->resume(asked->id); break;
        case Act::Now: download_manager->resume(asked->id, true); break;
        case Act::Cancel: download_manager->cancel(asked->id); break;
        case Act::Remove: download_manager->remove(asked->id); break;
        case Act::Again:
            if (std::optional<net::Url> const where = one ? net::parse_url(one->url) : std::nullopt)
                download_manager->start(*where, one->referrer, one->container);
            break;
        }
        refresh_downloads_panel();
        // (The reader is in it: it need not open again for what it began.)
        downloads_announced = download_list->additions();
        return;
    }
    if (downloads_panel->done())
        close_downloads_panel();
}

void Browser::Impl::open_what_is_done()
{
    std::uint64_t const changes = download_list->changes();
    if (open_when_done.empty() || std::exchange(downloads_opened_at, changes) == changes)
        return;
    for (auto it = open_when_done.begin(); it != open_when_done.end();) {
        std::optional<DownloadEntry> const one = download_list->find(*it);
        if (one && one->state != DownloadState::Done && one->state != DownloadState::Canceled) {
            ++it;
            continue;
        }
        it = open_when_done.erase(it);
        if (one && one->state == DownloadState::Done) {
            if (Tab* const tab = active_tab())
                say_status(*tab, open_download(*one, platform::OpenAs::File));
        }
    }
}

bool Browser::Impl::advance_downloads_panel()
{
    if (engine_self)
        return false;
    open_what_is_done();
    double const now = script_now();
    if (std::uint64_t const added = download_list->additions(); std::exchange(downloads_announced, added) != added) {
        downloads_panel_until = now + downloads_panel_stays_ms;
        // Not over something the reader is in the middle of, and not
        // where the page in front is the list itself.
        Tab const* const front = active_tab();
        if (!downloads_panel && settings().downloads_panel && window_visible && !menus_open() && !palette_open && !builtin_chooser && !open_chooser
            && !panel && !carry && front && !shows_downloads(*front)) {
            open_downloads_panel(false);
            return true;
        }
    }
    if (!downloads_panel)
        return false;
    bool drawn = false;
    bool const changed = download_list->changes() != downloads_panel_changes;
    if (changed || (now - downloads_panel_drawn_at >= downloads_panel_step_ms
            && (download_list->progress() != downloads_panel_progress || now - downloads_panel_drawn_at >= 1000))) {
        if (changed)
            downloads_panel_until = std::max(downloads_panel_until, now + downloads_panel_stays_ms);
        drawn = refresh_downloads_panel();
    }
    if (downloads_panel->move_unknown(busy_place()))
        drawn = true;
    if (downloads_panel->advance_bars(now, download_bars_still()))
        drawn = true;
    if (bar_kit && downloads_panel->bars_move(download_bars_still())) {
        bar_kit->pictures.advance(now, download_bars_still());
        drawn |= std::exchange(panel_pictures_drawn, bar_kit->pictures.turns()) != bar_kit->pictures.turns();
    }
    if (!downloads_panel_taken && now >= downloads_panel_until && !over_downloads_panel(mouse_x, mouse_y)) {
        close_downloads_panel();
        return true;
    }
    if (drawn)
        panel_dirty = true;
    return drawn;
}

std::optional<double> Browser::Impl::next_downloads_panel_ms()
{
    if (!downloads_panel || !window_visible)
        return std::nullopt;
    std::optional<double> due;
    if (download_list->downloading() > 0)
        due = downloads_panel->has_unknown() && !css::page_preferences().reduced_motion ? busy_step_ms : 250.0;
    if (downloads_panel->bars_move(download_bars_still()))
        due = std::min(due.value_or(DownloadBar::step_ms), DownloadBar::step_ms);
    if (!downloads_panel_taken) {
        double const left = std::max(over_downloads_panel(mouse_x, mouse_y) ? 250.0 : 0.0, downloads_panel_until - script_now());
        due = std::min(due.value_or(left), left);
    }
    return due;
}

std::string Browser::Impl::downloads_text() const
{
    std::string out;
    for (DownloadEntry const& one : download_list->entries())
        out += (out.empty() ? "" : " | ")
            + (one.state == DownloadState::Downloading ? one.file_name + " [downloading]"
                    : one.state == DownloadState::Waiting ? one.file_name + " [waiting]"
                    : one.state == DownloadState::Paused ? one.file_name + " [paused]"
                    : one.state == DownloadState::Canceled ? one.file_name + " [canceled]"
                    : one.error.empty() ? one.file_name
                                        : "(" + one.file_name + ")");
    return out;
}

std::string Browser::Impl::history_day(WallTime const& of, WallTime const& today, WallTime const& yesterday) const
{
    std::string const date = history_day_words(of.year, of.month, of.day, of.weekday);
    auto const same = [&of](WallTime const& other) { return of.year == other.year && of.month == other.month && of.day == other.day; };
    if (same(today))
        return "Today \xE2\x80\x94 " + date;
    if (same(yesterday))
        return "Yesterday \xE2\x80\x94 " + date;
    return date;
}

std::string Browser::Impl::history_document(net::Url const& url, HistoryEntry& entry, bool own_page)
{
    HistoryRequest request = history_request_of(url.query);
    bool const asked = request.acts();
    if (!own_page && asked) {
        request.remove.reset();
        request.forget.reset();
        request.clear = false;
    }
    HistoryPageContent content;
    content.notice = std::move(history_notice);
    history_notice.clear();
    if (request.remove)
        content.notice = history_store->remove_visit(*request.remove) ? "Removed that visit from history." : "That visit is no longer in history.";
    if (request.forget) {
        std::size_t const gone = history_store->remove_url(*request.forget);
        content.notice = "Removed " + std::to_string(gone) + (gone == 1 ? " visit" : " visits") + " to " + *request.forget + ".";
    }
    if (request.clear)
        content.notice = clear_browsing_data(request);
    if (asked) {
        if (std::optional<net::Url> const view = net::parse_url(history_view_address(request))) {
            entry.url = *view;
            entry.final_url = *view;
        }
    }
    std::int64_t const now = unix_now();
    history_store->expire(now);
    content.view = request;
    content.kept = history_store->size();
    content.kept_days = history_store->kept_days();
    if (!request.clear_view) {
        std::vector<HistoryVisit> const visits
            = history_store->visits(request.search, content.per_page, request.page * content.per_page, &content.total);
        WallTime const today = local_time(now);
        WallTime const yesterday = local_time(now - 24 * 60 * 60);
        for (HistoryVisit const& visit : visits) {
            WallTime const at = local_time(visit.time);
            content.rows.push_back(HistoryRow { visit, history_day(at, today, yesterday), history_time_words(at.hour, at.minute) });
        }
    }
    refresh_hover();
    dirty.mark();
    return history_page(content);
}

void Browser::Impl::clear_for_close()
{
    Settings const set = settings();
    if (engine_self || (!set.clear_history_on_close && !set.clear_cookies_on_close && !set.clear_cache_on_close))
        return;
    HistoryRequest all;
    all.range = "all";
    all.history = set.clear_history_on_close;
    all.cookies = set.clear_cookies_on_close;
    all.cache = set.clear_cache_on_close;
    clear_browsing_data(all);
    if (set.clear_history_on_close)
        closed_tabs.clear(); // the tabs closed in the run are its history too
}

std::string Browser::Impl::clear_browsing_data(HistoryRequest const& request)
{
    std::int64_t const now = unix_now();
    std::optional<std::int64_t> const from = history_range_start(request.range, now);
    if (!from)
        return "That is no time range to clear.";
    if (!request.history && !request.cookies && !request.cache)
        return "Nothing was marked to clear.";
    std::string cleared;
    auto const add = [&cleared](std::string const& words) { cleared += (cleared.empty() ? "" : ", ") + words; };
    if (request.history) {
        std::size_t const gone = history_store->clear(*from, std::numeric_limits<std::int64_t>::max());
        add(std::to_string(gone) + (gone == 1 ? " visit" : " visits"));
    }
    if (request.cookies || request.cache) {
        Loader::Cleared const gone = loader.clear_data(*from, request.cookies, request.cache);
        if (request.cookies) {
            std::size_t const areas = clear_site_storage(*from);
            add(std::to_string(gone.cookies) + (gone.cookies == 1 ? " cookie" : " cookies"));
            add("the stored data of " + std::to_string(areas) + (areas == 1 ? " site" : " sites"));
        }
        if (request.cache)
            add(std::to_string(gone.cached) + (gone.cached == 1 ? " cached file" : " cached files"));
    }
    return "Cleared from " + history_range_words(request.range) + ": " + cleared + ".";
}

std::string Browser::Impl::today() const
{
    WallTime const now = wall_clock ? wall_clock() : local_now();
    char text[16];
    std::snprintf(text, sizeof text, "%04d-%02d-%02d", now.year % 10000, now.month % 100, now.day % 100);
    return text;
}

}
