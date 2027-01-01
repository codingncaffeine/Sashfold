#include "storage/IndexedDbSession.h"

#include <algorithm>
#include <limits>

namespace sashfold::idb {

// --- The schema ---

IndexInfo* StoreInfo::index_named(std::u16string_view wanted)
{
    for (auto& [index_id, index] : indexes) {
        if (index.name == wanted)
            return &index;
    }
    return nullptr;
}

std::vector<std::u16string> StoreInfo::index_names() const
{
    std::vector<std::u16string> names;
    for (auto const& [index_id, index] : indexes)
        names.push_back(index.name);
    std::sort(names.begin(), names.end());
    return names;
}

StoreInfo* Schema::store_named(std::u16string_view wanted)
{
    for (auto& [store_id, store] : stores) {
        if (store.name == wanted)
            return &store;
    }
    return nullptr;
}

StoreInfo* Schema::store(std::uint64_t id)
{
    auto const found = stores.find(id);
    return found == stores.end() ? nullptr : &found->second;
}

std::vector<std::u16string> Schema::store_names() const
{
    std::vector<std::u16string> names;
    for (auto const& [store_id, store] : stores)
        names.push_back(store.name);
    std::sort(names.begin(), names.end());
    return names;
}

namespace {

Schema schema_of(DatabaseState const& state)
{
    Schema schema;
    for (auto const& [id, store] : state.stores) {
        StoreInfo& info = schema.stores[id];
        info = { id, store.name, store.key_path, store.auto_increment, {} };
        for (auto const& [index_id, index] : store.indexes)
            info.indexes[index_id] = { index_id, index.name, index.key_path, index.unique, index.multi_entry };
    }
    return schema;
}

// --- Walking the records ------------------------------------------------------------------------------

struct Step {
    Key key; // the record's key, or its index key
    Key primary; // the record's key
};

// The record of a store a cursor goes to next (section 7.4.3, "iterate a
// cursor"): past `position`, at or past `target`, inside the range.
std::optional<Step> step_store(StoreState& store, Direction direction, KeyRange const& range, std::optional<Key> const& position,
    std::optional<Key> const& target)
{
    auto& records = store.records;
    Key const* bound = nullptr;
    bool strict = false;
    bool const forward = is_next(direction);
    auto consider = [&](Key const& key, bool is_strict) {
        if (bound == nullptr) {
            bound = &key;
            strict = is_strict;
            return;
        }
        int const order = compare(key, *bound);
        if ((forward ? order > 0 : order < 0) || (order == 0 && is_strict)) {
            bound = &key;
            strict = is_strict;
        }
    };
    if (forward) {
        if (range.lower)
            consider(*range.lower, range.lower_open);
    } else if (range.upper) {
        consider(*range.upper, range.upper_open);
    }
    if (target)
        consider(*target, false);
    if (position)
        consider(*position, true);
    if (forward) {
        auto const at = bound == nullptr ? records.begin() : strict ? records.upper_bound(*bound) : records.lower_bound(*bound);
        if (at == records.end() || range.above_upper(at->first))
            return std::nullopt;
        return Step { at->first, at->first };
    }
    auto at = bound == nullptr ? records.end() : strict ? records.lower_bound(*bound) : records.upper_bound(*bound);
    if (at == records.begin())
        return std::nullopt;
    --at;
    if (range.below_lower(at->first))
        return std::nullopt;
    return Step { at->first, at->first };
}

// The same over an index's records, ordered by index key and then by
// primary key; a unique direction skips the rest of a key's records, and
// lands on the first of them either way.
std::optional<Step> step_index(IndexState& index, Direction direction, KeyRange const& range, std::optional<Key> const& position,
    std::optional<Key> const& object_position, std::optional<Key> const& target, std::optional<Key> const& target_primary)
{
    auto& entries = index.entries;
    using Iterator = decltype(entries.begin());
    IndexEntryLess const less;
    if (is_next(direction)) {
        Iterator best = entries.begin();
        auto later = [&](Iterator candidate) {
            if (best == entries.end())
                return;
            if (candidate == entries.end() || less(*best, *candidate))
                best = candidate;
        };
        if (range.lower)
            later(entries.lower_bound(IndexProbe { &*range.lower, nullptr, range.lower_open ? 1 : -1 }));
        if (target) {
            later(target_primary ? entries.lower_bound(IndexProbe { &*target, &*target_primary, 0 })
                                 : entries.lower_bound(IndexProbe { &*target, nullptr, -1 }));
        }
        if (position) {
            if (direction == Direction::NextUnique || !object_position)
                later(entries.lower_bound(IndexProbe { &*position, nullptr, 1 }));
            else
                later(entries.upper_bound(IndexProbe { &*position, &*object_position, 0 }));
        }
        if (best == entries.end() || range.above_upper(best->first))
            return std::nullopt;
        return Step { best->first, best->second };
    }
    Iterator end = entries.end();
    auto earlier = [&](Iterator candidate) {
        if (candidate == entries.end())
            return;
        if (end == entries.end() || less(*candidate, *end))
            end = candidate;
    };
    if (range.upper)
        earlier(entries.lower_bound(IndexProbe { &*range.upper, nullptr, range.upper_open ? -1 : 1 }));
    if (target) {
        earlier(target_primary ? entries.upper_bound(IndexProbe { &*target, &*target_primary, 0 })
                               : entries.lower_bound(IndexProbe { &*target, nullptr, 1 }));
    }
    if (position) {
        if (direction == Direction::PrevUnique || !object_position)
            earlier(entries.lower_bound(IndexProbe { &*position, nullptr, -1 }));
        else
            earlier(entries.lower_bound(IndexProbe { &*position, &*object_position, 0 }));
    }
    if (end == entries.begin())
        return std::nullopt;
    Iterator found = std::prev(end);
    if (range.below_lower(found->first))
        return std::nullopt;
    if (direction == Direction::PrevUnique) {
        Key const key = found->first;
        found = entries.lower_bound(IndexProbe { &key, nullptr, -1 });
    }
    return Step { found->first, found->second };
}

std::vector<Step> collect(StoreState& store, IndexState* index, Direction direction, KeyRange const& range, std::uint32_t count)
{
    std::vector<Step> out;
    std::optional<Key> position;
    std::optional<Key> object_position;
    while (count == 0 || out.size() < count) {
        std::optional<Step> found = index != nullptr ? step_index(*index, direction, range, position, object_position, std::nullopt, std::nullopt)
                                                     : step_store(store, direction, range, position, std::nullopt);
        if (!found)
            break;
        position = found->key;
        object_position = found->primary;
        out.push_back(std::move(*found));
    }
    return out;
}

// --- The session ------------------------------------------------------------------------------------

using Lock = std::lock_guard<std::mutex>;

class KeptSession final : public Session {
public:
    KeptSession(std::shared_ptr<Storage> storage, std::function<void(Told const&)> tell)
        : m_storage(std::move(storage))
        , m_tell(std::make_shared<std::function<void(Told const&)>>(std::move(tell)))
    {
    }

    ~KeptSession() override
    {
        Lock const lock(m_storage->mutex());
        for (auto& [number, transaction] : m_transactions)
            end(transaction, false);
        for (auto const& [number, connection] : m_connections) {
            if (!connection.entry->closed)
                m_storage->request_close(*connection.database, *connection.entry);
        }
        for (auto const& [number, database] : m_requests)
            m_storage->dequeue(*database, number);
    }

    ask::Answer ask(ask::Question const& question) override
    {
        Lock const lock(m_storage->mutex());
        return std::visit([this](auto const& asked) { return answer(asked); }, question);
    }

private:
    struct Connection {
        std::shared_ptr<ConnectionEntry> entry;
        Storage::Database* database = nullptr;
    };
    struct Transaction {
        std::shared_ptr<ScheduledTransaction> scheduled;
        Storage::Database* database = nullptr;
        UndoLog undo;
        std::optional<DatabaseState> before; // an upgrade's: the database as it was
        bool existed_before = true;
        // The key generator as it was before the last key it gave.
        std::optional<std::pair<std::uint64_t, double>> generator_before;
    };

    // --- What may be asked of what ---

    // The database of a request whose turn it is.
    Storage::Database* at_front(std::uint64_t request)
    {
        auto const found = m_requests.find(request);
        if (found == m_requests.end())
            return nullptr;
        std::deque<Storage::Database::Queued> const& queue = found->second->queue;
        return !queue.empty() && queue.front().id == request && queue.front().started ? found->second : nullptr;
    }

    Transaction* running(std::uint64_t number)
    {
        auto const found = m_transactions.find(number);
        return found != m_transactions.end() && found->second.scheduled->started ? &found->second : nullptr;
    }

    Transaction* upgrade(std::uint64_t number)
    {
        Transaction* const found = running(number);
        return found != nullptr && found->scheduled->mode == Mode::VersionChange ? found : nullptr;
    }

    StoreState* store_of(Transaction& transaction, std::uint64_t id) const
    {
        StoreState* const store = transaction.database->state.store(id);
        if (store == nullptr || transaction.scheduled->mode == Mode::VersionChange)
            return store;
        std::vector<std::u16string> const& scope = transaction.scheduled->scope;
        return std::find(scope.begin(), scope.end(), store->name) != scope.end() ? store : nullptr;
    }

    StoreState* upgraded_store(std::uint64_t transaction, std::uint64_t store)
    {
        Transaction* const found = upgrade(transaction);
        return found != nullptr ? store_of(*found, store) : nullptr;
    }

    struct Writing {
        Transaction* transaction = nullptr;
        StoreState* store = nullptr;
        UndoLog* undo = nullptr; // (an upgrade has the whole database as it was instead)
        explicit operator bool() const { return store != nullptr; }
    };
    Writing written(std::uint64_t transaction, std::uint64_t store)
    {
        Transaction* const found = running(transaction);
        if (found == nullptr || found->scheduled->mode == Mode::ReadOnly)
            return {};
        return { found, store_of(*found, store), found->scheduled->mode == Mode::ReadWrite ? &found->undo : nullptr };
    }

    // A store, and the index of it where one is named.
    struct Reading {
        StoreState* store = nullptr;
        IndexState* index = nullptr;
    };
    std::optional<Reading> read_from(std::uint64_t transaction, std::uint64_t store, std::optional<std::uint64_t> index)
    {
        Transaction* const found = running(transaction);
        Reading reading { found != nullptr ? store_of(*found, store) : nullptr, nullptr };
        if (reading.store == nullptr)
            return std::nullopt;
        if (index) {
            auto const named = reading.store->indexes.find(*index);
            if (named == reading.store->indexes.end())
                return std::nullopt;
            reading.index = &named->second;
        }
        return reading;
    }

    static ask::Records::One record_at(StoreState const& store, Step step, bool values)
    {
        ask::Records::One one;
        if (values) {
            if (auto const record = store.records.find(step.primary); record != store.records.end())
                one.value = record->second.value;
        }
        one.key = std::move(step.key);
        one.primary = std::move(step.primary);
        return one;
    }

    // --- Requests and connections ---

    ask::Answer answer(ask::Databases const&)
    {
        ask::Names names;
        for (auto& [name, version] : m_storage->databases())
            names.databases.push_back({ name, version });
        return names;
    }

    ask::Answer answer(ask::Queue const& asked)
    {
        std::uint64_t const request = m_storage->next_serial();
        Storage::Database& database = m_storage->database(asked.name);
        m_requests.emplace(request, &database);
        m_storage->enqueue(database, request, [tell = m_tell, request] { (*tell)({ Told::What::Front, request, 0, std::nullopt }); });
        return ask::Number { request };
    }

    ask::Answer answer(ask::Unqueue const& asked)
    {
        auto const found = m_requests.find(asked.request);
        if (found == m_requests.end())
            return ask::Refused {};
        Storage::Database& database = *found->second;
        m_requests.erase(found);
        m_storage->dequeue(database, asked.request);
        return ask::Done {};
    }

    ask::Answer answer(ask::Connect const& asked)
    {
        Storage::Database* const database = at_front(asked.request);
        if (database == nullptr)
            return ask::Refused {};
        ask::Connected is;
        is.old_version = database->exists ? database->state.version : 0;
        is.version = asked.version ? *asked.version : database->exists ? database->state.version : 1;
        if (is.old_version > is.version)
            return is;
        std::shared_ptr<ConnectionEntry> const entry = m_storage->connect(*database, is.old_version);
        is.connection = entry->id;
        is.schema = schema_of(database->state);
        entry->on_versionchange = [tell = m_tell, number = entry->id](std::uint64_t old_version, std::optional<std::uint64_t> new_version) {
            (*tell)({ Told::What::VersionChange, number, old_version, new_version });
        };
        std::erase_if(m_connections, [](auto const& one) { return one.second.entry->closed; });
        m_connections.emplace(entry->id, Connection { entry, database });
        return is;
    }

    ask::Answer answer(ask::TellOthers const& asked)
    {
        Storage::Database* const database = at_front(asked.request);
        if (database == nullptr)
            return ask::Refused {};
        for (auto const& other : database->connections) {
            if (other->id != asked.connection && !other->close_pending && other->on_versionchange)
                other->on_versionchange(asked.old_version, asked.new_version);
        }
        return ask::Done {};
    }

    ask::Answer answer(ask::OthersOpen const& asked)
    {
        Storage::Database* const database = at_front(asked.request);
        if (database == nullptr)
            return ask::Refused {};
        bool const open = m_storage->others_open(*database, asked.connection);
        if (open)
            database->close_watchers[asked.request]
                = [tell = m_tell, request = asked.request] { (*tell)({ Told::What::Closed, request, 0, std::nullopt }); };
        else
            database->close_watchers.erase(asked.request);
        return ask::Yes { open };
    }

    ask::Answer answer(ask::VersionOf const& asked)
    {
        Storage::Database* const database = at_front(asked.request);
        if (database == nullptr)
            return ask::Refused {};
        return ask::Number { database->exists ? database->state.version : 0 };
    }

    ask::Answer answer(ask::Erase const& asked)
    {
        Storage::Database* const database = at_front(asked.request);
        if (database == nullptr || m_storage->others_open(*database, 0))
            return ask::Refused {};
        m_storage->erase(*database);
        return ask::Done {};
    }

    ask::Answer answer(ask::Close const& asked)
    {
        auto const found = m_connections.find(asked.connection);
        if (found == m_connections.end())
            return ask::Refused {};
        m_storage->request_close(*found->second.database, *found->second.entry);
        return ask::Done {};
    }

    // --- Transactions ---

    ask::Answer answer(ask::Upgrade const& asked)
    {
        Storage::Database* const database = at_front(asked.request);
        auto const connection = m_connections.find(asked.connection);
        if (database == nullptr || connection == m_connections.end() || connection->second.database != database
            || connection->second.entry->close_pending || connection->second.entry->unfinished > 0 || m_storage->others_open(*database, asked.connection)
            || asked.version <= (database->exists ? database->state.version : 0))
            return ask::Refused {};
        Transaction transaction;
        transaction.database = database;
        transaction.existed_before = database->exists;
        transaction.before = database->state;
        database->exists = true;
        database->state.version = asked.version;
        connection->second.entry->version = asked.version;
        return begin(std::move(transaction), asked.connection, Mode::VersionChange, {});
    }

    ask::Answer answer(ask::Begin const& asked)
    {
        auto const connection = m_connections.find(asked.connection);
        if (connection == m_connections.end() || connection->second.entry->close_pending)
            return ask::Refused {};
        Transaction transaction;
        transaction.database = connection->second.database;
        return begin(std::move(transaction), asked.connection, asked.writes ? Mode::ReadWrite : Mode::ReadOnly, asked.scope);
    }

    ask::Answer begin(Transaction transaction, std::uint64_t connection, Mode mode, std::vector<std::u16string> scope)
    {
        auto const scheduled = std::make_shared<ScheduledTransaction>();
        scheduled->serial = m_storage->next_serial();
        scheduled->connection = connection;
        scheduled->mode = mode;
        scheduled->scope = std::move(scope);
        scheduled->on_start = [tell = m_tell, number = scheduled->serial] { (*tell)({ Told::What::MayStart, number, 0, std::nullopt }); };
        transaction.scheduled = scheduled;
        Storage::Database& database = *transaction.database;
        m_transactions.emplace(scheduled->serial, std::move(transaction));
        m_storage->schedule(database, scheduled);
        return ask::Number { scheduled->serial };
    }

    ask::Answer answer(ask::Finish const& asked)
    {
        auto const found = m_transactions.find(asked.transaction);
        if (found == m_transactions.end())
            return ask::Refused {};
        end(found->second, asked.commit);
        m_transactions.erase(found);
        return ask::Done {};
    }

    void end(Transaction& transaction, bool commit)
    {
        Storage::Database& database = *transaction.database;
        if (commit) {
            if (transaction.scheduled->mode != Mode::ReadOnly)
                m_storage->persist(database);
        } else if (transaction.before) {
            database.state = std::move(*transaction.before);
            database.exists = transaction.existed_before;
            if (auto const connection = m_connections.find(transaction.scheduled->connection); connection != m_connections.end())
                connection->second.entry->version = database.exists ? database.state.version : 0;
        } else {
            transaction.undo.revert();
        }
        m_storage->finish(database, *transaction.scheduled);
    }

    // --- The schema, in an upgrade ---

    ask::Answer answer(ask::CreateStore const& asked)
    {
        Transaction* const transaction = upgrade(asked.transaction);
        if (transaction == nullptr || transaction->database->state.store_named(asked.name) != nullptr)
            return ask::Refused {};
        DatabaseState& state = transaction->database->state;
        StoreState store;
        store.id = state.next_id++;
        store.name = asked.name;
        store.key_path = asked.key_path;
        store.auto_increment = asked.auto_increment;
        std::uint64_t const id = store.id;
        state.stores.emplace(id, std::move(store));
        return ask::Number { id };
    }

    ask::Answer answer(ask::DeleteStore const& asked)
    {
        if (upgraded_store(asked.transaction, asked.store) == nullptr)
            return ask::Refused {};
        upgrade(asked.transaction)->database->state.stores.erase(asked.store);
        return ask::Done {};
    }

    ask::Answer answer(ask::CreateIndex const& asked)
    {
        StoreState* const store = upgraded_store(asked.transaction, asked.store);
        if (store == nullptr || store->index_named(asked.name) != nullptr)
            return ask::Refused {};
        IndexState index;
        index.id = upgrade(asked.transaction)->database->state.next_id++;
        index.name = asked.name;
        index.key_path = asked.key_path;
        index.unique = asked.unique;
        index.multi_entry = asked.multi_entry;
        std::uint64_t const id = index.id;
        store->indexes.emplace(id, std::move(index));
        return ask::Number { id };
    }

    ask::Answer answer(ask::DeleteIndex const& asked)
    {
        StoreState* const store = upgraded_store(asked.transaction, asked.store);
        if (store == nullptr || store->indexes.erase(asked.index) == 0)
            return ask::Refused {};
        return ask::Done {};
    }

    ask::Answer answer(ask::Rename const& asked)
    {
        StoreState* const store = upgraded_store(asked.transaction, asked.store);
        if (store == nullptr)
            return ask::Refused {};
        if (asked.index) {
            auto const index = store->indexes.find(*asked.index);
            if (index == store->indexes.end() || store->index_named(asked.name) != nullptr)
                return ask::Refused {};
            index->second.name = asked.name;
        } else {
            if (upgrade(asked.transaction)->database->state.store_named(asked.name) != nullptr)
                return ask::Refused {};
            store->name = asked.name;
        }
        return ask::Done {};
    }

    ask::Answer answer(ask::FillIndex const& asked)
    {
        StoreState* const store = upgraded_store(asked.transaction, asked.store);
        auto const index = store != nullptr ? store->indexes.find(asked.index) : decltype(store->indexes.end()) {};
        if (store == nullptr || index == store->indexes.end() || !index->second.entries.empty())
            return ask::Refused {};
        std::vector<std::pair<Key, std::vector<Key>>> keys;
        keys.reserve(asked.records.size());
        for (ask::FillIndex::Of const& record : asked.records) {
            if (store->records.contains(record.primary))
                keys.emplace_back(record.primary, record.keys);
        }
        return ask::Yes { populate_index(*store, index->second, keys) };
    }

    // --- The records ---

    ask::Answer answer(ask::GenerateKey const& asked)
    {
        Writing const to = written(asked.transaction, asked.store);
        if (!to || !to.store->auto_increment)
            return ask::Refused {};
        to.transaction->generator_before.emplace(asked.store, to.store->current_number);
        return ask::Generated { generate_key(*to.store, to.undo) };
    }

    ask::Answer answer(ask::Put const& asked)
    {
        Writing const to = written(asked.transaction, asked.store);
        if (!to)
            return ask::Refused {};
        // A record refused keeps the generator where it was, as the shipping
        // engines do.
        auto const last = std::exchange(to.transaction->generator_before, std::nullopt);
        double const before = asked.generated && last && last->first == asked.store ? last->second : to.store->current_number;
        if (to.store->auto_increment && !asked.generated)
            possibly_update_key_generator(*to.store, asked.key, to.undo);
        if (asked.no_overwrite && to.store->records.contains(asked.key)) {
            to.store->current_number = before;
            return ask::PutWent { ask::PutWent::How::KeyExists };
        }
        Record record;
        for (ask::Put::IndexKeysOf const& keys : asked.index_keys) {
            if (to.store->indexes.contains(keys.index))
                record.index_keys.emplace_back(keys.index, keys.keys);
        }
        if (violates_unique_index(*to.store, asked.key, record.index_keys)) {
            to.store->current_number = before;
            return ask::PutWent { ask::PutWent::How::NotUnique };
        }
        record.value = asked.value;
        put_record(*to.store, asked.key, std::move(record), to.undo);
        return ask::PutWent { ask::PutWent::How::Stored };
    }

    ask::Answer answer(ask::Delete const& asked)
    {
        Writing const to = written(asked.transaction, asked.store);
        if (!to)
            return ask::Refused {};
        if (!asked.range.lower && !asked.range.upper)
            clear_records(*to.store, to.undo);
        else
            delete_records(*to.store, asked.range, to.undo);
        return ask::Done {};
    }

    ask::Answer answer(ask::Read const& asked)
    {
        std::optional<Reading> const from = read_from(asked.transaction, asked.store, asked.index);
        if (!from)
            return ask::Refused {};
        ask::Records records;
        for (Step& step : collect(*from->store, from->index, asked.direction, asked.range, asked.count))
            records.records.push_back(record_at(*from->store, std::move(step), asked.values));
        return records;
    }

    ask::Answer answer(ask::Count const& asked)
    {
        std::optional<Reading> const from = read_from(asked.transaction, asked.store, asked.index);
        if (!from)
            return ask::Refused {};
        KeyRange const& range = asked.range;
        std::uint64_t total = 0;
        if (from->index != nullptr) {
            auto const& entries = from->index->entries;
            auto at = range.lower ? entries.lower_bound(IndexProbe { &*range.lower, nullptr, range.lower_open ? 1 : -1 }) : entries.begin();
            for (; at != entries.end() && !range.above_upper(at->first); ++at)
                ++total;
        } else {
            auto const& records = from->store->records;
            auto at = !range.lower ? records.begin() : range.lower_open ? records.upper_bound(*range.lower) : records.lower_bound(*range.lower);
            for (; at != records.end() && !range.above_upper(at->first); ++at)
                ++total;
        }
        return ask::Number { total };
    }

    ask::Answer answer(ask::Step const& asked)
    {
        std::optional<Reading> const from = read_from(asked.transaction, asked.store, asked.index);
        if (!from)
            return ask::Refused {};
        std::optional<Key> position = asked.position;
        std::optional<Key> store_position = asked.store_position;
        std::optional<Step> found;
        for (std::uint32_t i = 0; i < asked.steps; ++i) {
            found = from->index != nullptr
                ? step_index(*from->index, asked.direction, asked.range, position, store_position, asked.target, asked.target_primary)
                : step_store(*from->store, asked.direction, asked.range, position, asked.target);
            if (!found)
                break;
            position = found->key;
            store_position = found->primary;
        }
        ask::Records records;
        if (found)
            records.records.push_back(record_at(*from->store, std::move(*found), asked.values));
        return records;
    }

    std::shared_ptr<Storage> m_storage;
    std::shared_ptr<std::function<void(Told const&)>> m_tell;
    std::map<std::uint64_t, Storage::Database*> m_requests; // in the queue of the database each is for
    std::map<std::uint64_t, Connection> m_connections;
    std::map<std::uint64_t, Transaction> m_transactions; // not finished
};

class KeptDatabases final : public Databases {
public:
    explicit KeptDatabases(std::shared_ptr<Storage> storage)
        : m_storage(std::move(storage))
    {
    }
    std::unique_ptr<Session> begin_session(std::function<void(Told const&)> tell) override
    {
        return std::make_unique<KeptSession>(m_storage, std::move(tell));
    }

private:
    std::shared_ptr<Storage> m_storage;
};

}

std::shared_ptr<Databases> databases_of(std::shared_ptr<Storage> storage)
{
    return std::make_shared<KeptDatabases>(std::move(storage));
}

}
