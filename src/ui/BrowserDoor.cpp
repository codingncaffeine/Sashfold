#include "ui/BrowserImpl.h"

#include "ui/PageNews.h"
#include "ui/ProfileDoor.h"

// The profile's stores as a page reaches them (ui/ProfileDoor.h): the page's
// side, which asks and keeps a copy, and the window's side, which answers on
// whichever thread asks, under the stores' lock.

namespace sashfold::ui {

namespace door {

std::vector<std::uint8_t> encode(Question const& question) { return encode_one_of(question); }
std::vector<std::uint8_t> encode(Answer const& answer) { return encode_one_of(answer); }
std::optional<Question> decode_question(std::uint8_t const* bytes, std::size_t size) { return decode_one_of<Question>(bytes, size); }
std::optional<Answer> decode_answer(std::uint8_t const* bytes, std::size_t size) { return decode_one_of<Answer>(bytes, size); }

}

// --- The window's side ---

// What is asked of the profile for an address is for the page's own site,
// whatever the page says.
bool Browser::Impl::Engine::may_ask(door::Question const& question) const
{
    if (!site)
        return true;
    if (auto const* const open = std::get_if<door::OpenArea>(&question))
        return site->may_store_in(open->origin, "the storage");
    if (auto const* const change = std::get_if<door::ChangeArea>(&question))
        return site->may_store_in(change->origin, "the storage");
    // (A frame's cookies are its own site's, as the page's visitor.)
    if (auto const* const read = std::get_if<door::CookiesOf>(&question))
        return site->may_speak_for(read->first_party ? *read->first_party : read->url, "the cookies");
    if (auto const* const set = std::get_if<door::SetCookie>(&question))
        return site->may_speak_for(set->first_party ? *set->first_party : set->url, "a cookie");
    if (auto const* const visit = std::get_if<door::NoteVisit>(&question))
        return site->may_speak_for(visit->url, "a visit");
    if (auto const* const named = std::get_if<door::NameVisit>(&question))
        return site->may_speak_for(named->url, "the title");
    if (auto const* const may = std::get_if<door::SitePermission>(&question))
        return site->may_speak_for(may->origin, "a permission");
    if (auto const* const secret = std::get_if<door::CaptureSecret>(&question))
        return site->may_speak_for(secret->origin, "the devices' names");
    return true;
}

std::vector<std::uint8_t> Browser::Impl::answer_at_door(Engine& engine, std::vector<std::uint8_t> const& bytes)
{
    std::optional<door::Question> question = door::decode_question(bytes.data(), bytes.size());
    if (!question) {
        std::cerr << "what a page asked of the profile could not be read (" << bytes.size() << " bytes)\n";
        return door::encode(door::Answer { door::Refused {} });
    }
    bool news = false;
    door::Answer answer;
    if (!engine.may_ask(*question))
        return door::encode(answer);
    if (auto const* const open = std::get_if<door::OpenArea>(&*question)) {
        std::string const key = storage_key(engine.container, open->origin);
        std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
        bindings::StorageArea const& area = storage[key];
        door::AreaIs is;
        is.number = area.changes;
        is.items.reserve(area.items.size());
        for (auto const& [name, value] : area.items)
            is.items.push_back({ name, value });
        engine.areas_open.insert(key);
        answer = std::move(is);
    } else if (auto const* const change = std::get_if<door::ChangeArea>(&*question)) {
        std::string const key = storage_key(engine.container, change->origin);
        std::scoped_lock const lock(stores_mutex, bindings::storage_areas_mutex());
        // (Only one it has opened: the page changes what it has seen.)
        if (engine.areas_open.contains(key)) {
            bindings::StorageArea& area = storage[key];
            std::optional<std::string> old;
            bindings::StorageChange const made = bindings::change_storage(area, change->key, change->value, old);
            if (made == bindings::StorageChange::Made) {
                area_news.push_back({ engine.number, key, { change->origin, change->key, std::move(old), change->value, change->url, area.changes, true } });
                news = true;
            }
            answer = door::AreaTook { made != bindings::StorageChange::NoRoom, area.changes };
        }
    } else if (auto const* const read = std::get_if<door::CookiesOf>(&*question)) {
        std::optional<net::Url> const url = net::parse_url(read->url);
        std::optional<net::Url> const party = read->first_party ? net::parse_url(*read->first_party) : std::nullopt;
        if (url && party.has_value() == read->first_party.has_value())
            answer = door::CookiesAre { loader.cookies_for(*url, engine.container, party ? &*party : nullptr) };
    } else if (auto const* const set = std::get_if<door::SetCookie>(&*question)) {
        std::optional<net::Url> const url = net::parse_url(set->url);
        std::optional<net::Url> const party = set->first_party ? net::parse_url(*set->first_party) : std::nullopt;
        if (url && party.has_value() == set->first_party.has_value()) {
            loader.set_cookie(*url, set->line, engine.container, party ? &*party : nullptr);
            answer = door::Done {};
        }
    } else if (auto const* const visit = std::get_if<door::NoteVisit>(&*question)) {
        if (!is_private(engine.container)) {
            history_store->visit(visit->url, visit->title, unix_now(), visit->typed);
            answer = door::Done {};
        }
    } else if (auto const* const named = std::get_if<door::NameVisit>(&*question)) {
        if (!is_private(engine.container)) {
            history_store->set_title(named->url, named->title);
            answer = door::Done {};
        }
    } else if (auto const* const may = std::get_if<door::SitePermission>(&*question)) {
        SiteRules::Answer const said = site_rules->answer(may->permission, may->origin);
        answer = door::PermissionIs { said == SiteRules::Answer::Unsaid ? std::nullopt : std::optional(said == SiteRules::Answer::Allow) };
    } else if (auto const* const secret = std::get_if<door::CaptureSecret>(&*question)) {
        if (!is_private(engine.container))
            answer = door::SecretIs { site_rules->capture_secret(secret->origin, unix_now()) };
    } else if (auto const* const save = std::get_if<door::SaveFile>(&*question)) {
        std::string const folder = download_manager->directory();
        if (std::optional<net::Url> const url = net::parse_url(save->url); url && !folder.empty()) {
            std::string const name = safe_file_name(save->name);
            DownloadResult const saved = save_download(folder, name, save->bytes, *url, save->referrer);
            answer = door::DownloadIs { list_download(saved, name, save->url, save->type, save->bytes.size()), saved.file_name, saved.error };
        }
    } else if (auto const* const start = std::get_if<door::StartDownload>(&*question)) {
        if (std::optional<net::Url> const url = net::parse_url(start->url)) {
            std::uint64_t const id
                = download_manager->start(*url, start->referrer, engine.container, start->name.empty() ? std::string() : safe_file_name(start->name));
            std::optional<DownloadEntry> const listed = id != 0 ? download_list->find(id) : std::nullopt;
            answer = door::DownloadIs { listed ? id : 0, listed ? listed->file_name : std::string(), {} };
        }
    } else if (auto const* const file = std::get_if<door::TakeTheme>(&*question)) {
        std::string const folder = [&] {
            std::lock_guard<std::mutex> const lock(stores_mutex);
            return user_themes_directory;
        }();
        if (std::optional<Browser::ThemePreset> made = converted_theme(file->name, file->type, file->bytes, folder)) {
            answer = door::ThemeTaken { made->name };
            std::lock_guard<std::mutex> const lock(stores_mutex);
            engine.theme_taken = made->name;
            themes_come.push_back(std::move(*made));
            news = true;
        }
    } else if (auto const* const secure = std::get_if<door::RequiresHttps>(&*question)) {
        answer = door::HttpsIs { loader.requires_https(secure->host), site_rules->plain_http_allowed(secure->host) };
    } else if (auto const* const hides = std::get_if<door::HiddenOn>(&*question)) {
        net::Blocklists const* const lists = loader.content_lists();
        answer = door::HiddenAre { lists ? lists->hidden_selectors(hides->host) : std::vector<std::string> {} };
    } else if (auto* const package = std::get_if<door::OfferExtension>(&*question)) {
        if (std::optional<ext::Offer> const offer = extensions->offer_archive(std::move(package->bytes), package->name))
            answer = door::ExtensionOffered { offer->token, offer->entry.name };
    } else if (std::shared_ptr<Spelling> const spelling = [&] {
                   std::lock_guard<std::mutex> const lock(stores_mutex);
                   return spell;
               }()) {
        if (auto const* const check = std::get_if<door::Misspelled>(&*question)) {
            door::MisspelledAre are;
            for (auto const& [from, to] : spelling->misspelled(check->text))
                are.words.push_back({ from, to });
            answer = std::move(are);
        } else if (auto const* const wrong = std::get_if<door::Spellings>(&*question)) {
            answer = door::SpellingsAre { spelling->suggest(wrong->word) };
        } else if (auto const* const word = std::get_if<door::AddWord>(&*question)) {
            spelling->add_word(word->word);
            answer = door::Done {};
        } else if (std::holds_alternative<door::SpellingLanguages>(*question)) {
            answer = door::LanguagesAre { spelling->language(), spelling->languages() };
        } else if (auto const* const choice = std::get_if<door::ChooseSpelling>(&*question)) {
            std::vector<std::string> const known = spelling->languages();
            if (choice->on)
                spelling->set_enabled(*choice->on);
            if (choice->language && std::find(known.begin(), known.end(), *choice->language) != known.end())
                spelling->set_language(*choice->language);
            answer = door::Done {};
            news = true;
        }
    }
    if (news && engine.wake_shell)
        engine.wake_shell(); // which tells the other pages of it
    return door::encode(answer);
}

void Browser::Impl::area_emptied(std::string const& key, std::uint64_t number)
{
    std::size_t const newline = key.find('\n');
    area_news.push_back({ 0, key, { key.substr(newline + 1), std::nullopt, std::nullopt, std::nullopt, {}, number, false } });
}

bool Browser::Impl::take_themes_come()
{
    std::vector<Browser::ThemePreset> come;
    {
        std::lock_guard<std::mutex> const lock(stores_mutex);
        come.swap(themes_come);
    }
    for (Browser::ThemePreset const& one : come)
        offer_theme(one);
    return !come.empty();
}

bool Browser::Impl::tell_area_news()
{
    std::vector<AreaNews> told;
    {
        std::lock_guard<std::mutex> const lock(stores_mutex);
        told.swap(area_news);
    }
    for (AreaNews const& one : told) {
        auto const tell = [&](Tab& tab) {
            if (!tab.engine || tab.engine->number == one.from)
                return;
            {
                std::lock_guard<std::mutex> const lock(stores_mutex);
                if (!tab.engine->areas_open.contains(one.key))
                    return;
            }
            tell_page(tab, one.change);
        };
        for (Tab& tab : tabs)
            tell(tab);
        for (SidePage& side : side_pages)
            tell(*side.tab);
    }
    return !told.empty();
}

news::SpellingIs Browser::Impl::spelling_now() const
{
    if (!spell)
        return {};
    return { true, spell->ready(), spell->enabled(), (spell_services << 32) + spell->version() };
}

void Browser::Impl::tell_spelling()
{
    news::SpellingIs const now = spelling_now();
    if (std::exchange(spelling_told, now) == now)
        return;
    tell_pages(now);
    for (SidePage& side : side_pages) {
        if (side.tab->engine)
            tell_page(*side.tab, now);
    }
}

// --- The page's side ---

namespace {

// Spelling as a page has it: what it was told, and the rest asked for.
class AskingSpelling final : public Spelling {
public:
    explicit AskingSpelling(std::function<door::Answer(door::Question const&)> ask)
        : m_ask(std::move(ask))
    {
    }
    news::SpellingIs told;

    bool ready() const override { return told.ready; }
    std::uint64_t version() const override { return told.version; }
    bool enabled() const override { return told.enabled; }
    std::string language() const override { return answer<door::LanguagesAre>(door::SpellingLanguages {}).chosen; }
    std::vector<std::string> languages() const override { return answer<door::LanguagesAre>(door::SpellingLanguages {}).all; }
    void set_language(std::string language) override { m_ask(door::ChooseSpelling { std::nullopt, std::move(language) }); }
    void set_enabled(bool enabled) override
    {
        told.enabled = enabled;
        m_ask(door::ChooseSpelling { enabled, std::nullopt });
    }
    std::vector<std::pair<std::size_t, std::size_t>> misspelled(std::u32string_view text) override
    {
        std::vector<std::pair<std::size_t, std::size_t>> found;
        if (!told.ready || !told.enabled || text.empty())
            return found;
        for (door::MisspelledAre::Word const& word : answer<door::MisspelledAre>(door::Misspelled { std::u32string(text) }).words) {
            if (word.start < word.end && word.end <= text.size())
                found.emplace_back(static_cast<std::size_t>(word.start), static_cast<std::size_t>(word.end));
        }
        return found;
    }
    std::vector<std::u32string> suggest(std::u32string_view word) override
    {
        return answer<door::SpellingsAre>(door::Spellings { std::u32string(word) }).spellings;
    }
    void add_word(std::u32string const& word) override { m_ask(door::AddWord { word }); }

private:
    template<typename Wanted> Wanted answer(door::Question const& question) const
    {
        door::Answer said = m_ask(question);
        auto* const wanted = std::get_if<Wanted>(&said);
        return wanted ? std::move(*wanted) : Wanted {};
    }
    std::function<door::Answer(door::Question const&)> m_ask;
};

}

void Browser::Impl::hear_spelling(news::SpellingIs const& told)
{
    if (!told.there) {
        spell = nullptr;
        spell_seen = 0;
        return;
    }
    if (!spell)
        spell = std::make_shared<AskingSpelling>([this](door::Question const& question) { return ask_door(question); });
    auto& asking = static_cast<AskingSpelling&>(*spell);
    bool const turned = asking.told.enabled != told.enabled;
    asking.told = told;
    if (turned && spell_seen != 0) // (else every text is checked at the next step)
        spelling_changed();
}

door::Answer Browser::Impl::ask_door(door::Question const& question) const
{
    std::vector<std::uint8_t> const asked = door::encode(question);
    std::vector<std::uint8_t> const bytes = engine_self->away ? engine_self->away->profile(asked) : engine_self->shell->answer_at_door(*engine_self, asked);
    return door::decode_answer(bytes.data(), bytes.size()).value_or(door::Refused {});
}

void Browser::Impl::visited(std::string const& url, std::string const& title, bool typed)
{
    if (engine_self)
        ask_door(door::NoteVisit { url, title, typed });
    else
        history_store->visit(url, title, unix_now(), typed);
}

void Browser::Impl::visit_named(std::string const& url, std::string const& title)
{
    if (engine_self)
        ask_door(door::NameVisit { url, title });
    else
        history_store->set_title(url, title);
}

std::optional<bool> Browser::Impl::site_may(std::string_view permission, std::string const& origin) const
{
    if (engine_self) {
        door::Answer const answer = ask_door(door::SitePermission { std::string(permission), origin });
        auto const* const is = std::get_if<door::PermissionIs>(&answer);
        return is ? is->allowed : std::nullopt;
    }
    SiteRules::Answer const said = site_rules->answer(permission, origin);
    return said == SiteRules::Answer::Unsaid ? std::nullopt : std::optional(said == SiteRules::Answer::Allow);
}

std::string Browser::Impl::capture_secret_of(std::string_view origin)
{
    if (!engine_self)
        return site_rules->capture_secret(origin, unix_now());
    door::Answer answer = ask_door(door::CaptureSecret { std::string(origin) });
    auto* const is = std::get_if<door::SecretIs>(&answer);
    return is ? std::move(is->secret) : std::string();
}

bool Browser::Impl::plain_http_allowed(std::string const& host) const
{
    if (!window_away())
        return site_rules->plain_http_allowed(host);
    door::Answer const answer = ask_door(door::RequiresHttps { host });
    auto const* const is = std::get_if<door::HttpsIs>(&answer);
    return is && is->plain_allowed;
}

bool Browser::Impl::requires_https(std::string const& host)
{
    if (!engine_self)
        return loader.requires_https(host);
    door::Answer const answer = ask_door(door::RequiresHttps { host });
    auto const* const is = std::get_if<door::HttpsIs>(&answer);
    return is && is->required;
}

std::vector<std::string> const& Browser::Impl::hidden_selectors(Tab const& tab, std::string const& host)
{
    // (A page's sheets are collected several times as it loads.)
    std::string of = tab.document_id + ' ' + host;
    if (hidden_of == of)
        return hidden;
    hidden_of = std::move(of);
    hidden.clear();
    if (!engine_self) {
        if (net::Blocklists const* const lists = loader.content_lists())
            hidden = lists->hidden_selectors(host);
        return hidden;
    }
    door::Answer answer = ask_door(door::HiddenOn { host });
    if (auto* const are = std::get_if<door::HiddenAre>(&answer))
        hidden = std::move(are->selectors);
    return hidden;
}

std::optional<std::pair<std::uint64_t, std::string>> Browser::Impl::offer_extension(std::string const& name, std::vector<std::uint8_t> const& bytes)
{
    if (!engine_self) {
        std::optional<ext::Offer> const offer = extensions->offer_archive(bytes, name);
        return offer ? std::optional(std::pair(offer->token, offer->entry.name)) : std::nullopt;
    }
    door::Answer answer = ask_door(door::OfferExtension { name, bytes });
    auto* const is = std::get_if<door::ExtensionOffered>(&answer);
    return is ? std::optional(std::pair(is->token, std::move(is->name))) : std::nullopt;
}

DownloadResult Browser::Impl::save_listed(std::string const& name, std::vector<std::uint8_t> const& bytes, net::Url const& url, std::string const& referrer,
    std::string const& type)
{
    if (!engine_self) {
        DownloadResult saved = save_download(downloads_directory, name, bytes, url, referrer);
        note_download(saved, name, url.serialize(), type, bytes.size());
        return saved;
    }
    door::Answer answer = ask_door(door::SaveFile { name, bytes, url.serialize(), referrer, type });
    DownloadResult saved;
    if (auto* const is = std::get_if<door::DownloadIs>(&answer)) {
        saved.file_name = std::move(is->file_name);
        saved.error = std::move(is->error);
        if (saved.error.empty())
            ask_where_to_save(is->id);
    } else {
        saved.error = "no downloads folder";
    }
    return saved;
}

std::optional<std::string> Browser::Impl::start_download(net::Url const& url, std::string const& referrer, std::string const& container,
    std::string const& name)
{
    std::uint64_t id = 0;
    std::string listed_as;
    if (engine_self) {
        door::Answer answer = ask_door(door::StartDownload { url.serialize(), referrer, name });
        if (auto* const is = std::get_if<door::DownloadIs>(&answer)) {
            id = is->id;
            listed_as = std::move(is->file_name);
        }
    } else {
        id = download_manager->start(url, referrer, container, name);
        std::optional<DownloadEntry> const listed = id != 0 ? download_list->find(id) : std::nullopt;
        if (!listed)
            return std::nullopt;
        listed_as = listed->file_name;
    }
    if (id == 0)
        return std::nullopt;
    ask_where_to_save(id);
    return listed_as;
}

std::string Browser::Impl::document_cookies(std::string const& container, net::Url const& asker, net::Url const* first_party)
{
    if (!engine_self)
        return loader.cookies_for(asker, container, first_party);
    door::Answer answer = ask_door(door::CookiesOf { asker.serialize(), first_party ? std::optional(first_party->serialize()) : std::nullopt });
    auto* const are = std::get_if<door::CookiesAre>(&answer);
    return are ? std::move(are->text) : std::string();
}

void Browser::Impl::set_document_cookie(std::string const& container, net::Url const& asker, net::Url const* first_party, std::string_view line)
{
    if (!engine_self) {
        loader.set_cookie(asker, line, container, first_party);
        return;
    }
    ask_door(door::SetCookie { asker.serialize(), first_party ? std::optional(first_party->serialize()) : std::nullopt, std::string(line) });
}

bindings::StorageArea* Browser::Impl::area_copy(std::string const& origin)
{
    std::unique_ptr<AreaCopy>& copy = area_copies[origin];
    if (copy)
        return &copy->area;
    copy = std::make_unique<AreaCopy>();
    door::Answer answer = ask_door(door::OpenArea { origin });
    if (auto* const is = std::get_if<door::AreaIs>(&answer)) {
        for (door::AreaIs::Item& item : is->items)
            copy->area.items.emplace_back(std::move(item.key), std::move(item.value));
        copy->opened_at = is->number;
    }
    copy->area.ask_first = [this, origin, held = copy.get()](std::optional<std::string> const& key, std::optional<std::string> const& value,
                               std::string const& url) {
        door::Answer const said = ask_door(door::ChangeArea { origin, key, value, url });
        auto const* const took = std::get_if<door::AreaTook>(&said);
        if (!took || !took->taken)
            return false;
        if (key)
            held->own[*key] = took->number;
        else
            held->own_clear = took->number;
        return true;
    };
    return &copy->area;
}

void Browser::Impl::hear_area_change(news::AreaChanged const& told)
{
    auto const found = area_copies.find(told.origin);
    if (found == area_copies.end() || told.number <= found->second->opened_at)
        return; // (in the copy since it was made)
    AreaCopy& copy = *found->second;
    // What the page itself has written since stands: the store took this
    // change before it.
    auto const older_than_own = [&](std::string const& key) {
        auto const own = copy.own.find(key);
        return copy.own_clear >= told.number || (own != copy.own.end() && own->second >= told.number);
    };
    {
        std::lock_guard<std::mutex> const lock(bindings::storage_areas_mutex());
        std::optional<std::string> old;
        if (!told.key)
            std::erase_if(copy.area.items, [&](auto const& item) { return !older_than_own(item.first); });
        else if (!older_than_own(*told.key))
            bindings::change_storage(copy.area, told.key, told.value, old, false);
    }
    if (told.heard)
        bindings::storage_changed_elsewhere(copy.area, told.key, told.old, told.value, told.url);
}

}
