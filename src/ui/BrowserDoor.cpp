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

std::vector<std::uint8_t> Browser::Impl::answer_at_door(Engine& engine, std::vector<std::uint8_t> const& bytes)
{
    std::optional<door::Question> const question = door::decode_question(bytes.data(), bytes.size());
    if (!question) {
        std::cerr << "what a page asked of the profile could not be read (" << bytes.size() << " bytes)\n";
        return door::encode(door::Answer { door::Refused {} });
    }
    bool news = false;
    door::Answer answer;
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
    }
    if (news && engine.wake_shell)
        engine.wake_shell(); // which tells the other pages over the area
    return door::encode(answer);
}

void Browser::Impl::area_emptied(std::string const& key, std::uint64_t number)
{
    std::size_t const newline = key.find('\n');
    area_news.push_back({ 0, key, { key.substr(newline + 1), std::nullopt, std::nullopt, std::nullopt, {}, number, false } });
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

// --- The page's side ---

door::Answer Browser::Impl::ask_door(door::Question const& question) const
{
    std::vector<std::uint8_t> const bytes = engine_self->shell->answer_at_door(*engine_self, door::encode(question));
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
