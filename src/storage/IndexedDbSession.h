#pragma once

// How a realm works with an origin's databases (storage/IndexedDb.h): by
// questions and answers of plain values that can cross to another process as
// bytes (core/Wire.h). The databases, the transactions with what undoes them,
// the connections and the queue of requests are all on the answering side; a
// realm has numbers for them, and a copy of a database's schema, which
// changes under nobody: only an upgrade changes it, and there is one
// connection while that runs.
//
// What is asked is held against what is so: a transaction that has not
// started or is over, a store outside its scope, a write in one that only
// reads, an upgrade or a deletion while others are connected is refused.
//
// The order of Question, Answer and Told::What is the wire's: a new one goes
// at its end.

#include "core/Wire.h"
#include "storage/IndexedDb.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace sashfold::idb {

// The order a cursor or a read goes in (section 4.8).
enum class Direction : std::uint8_t { Next, NextUnique, Prev, PrevUnique };
inline bool is_next(Direction direction) { return direction == Direction::Next || direction == Direction::NextUnique; }

// A database as its schema has it.
struct IndexInfo {
    std::uint64_t id = 0;
    std::u16string name;
    KeyPath key_path;
    bool unique = false;
    bool multi_entry = false;
    template<typename Wire> void fields(Wire& wire) { wire(id, name, key_path, unique, multi_entry); }
    bool operator==(IndexInfo const&) const = default;
};
struct StoreInfo {
    std::uint64_t id = 0;
    std::u16string name;
    KeyPath key_path;
    bool auto_increment = false;
    std::map<std::uint64_t, IndexInfo> indexes; // by id

    IndexInfo* index_named(std::u16string_view name);
    std::vector<std::u16string> index_names() const; // sorted, as a DOMStringList lists them
    template<typename Wire> void fields(Wire& wire) { wire(id, name, key_path, auto_increment, indexes); }
    bool operator==(StoreInfo const&) const = default;
};
struct Schema {
    std::map<std::uint64_t, StoreInfo> stores; // by id

    StoreInfo* store_named(std::u16string_view name);
    StoreInfo* store(std::uint64_t id);
    std::vector<std::u16string> store_names() const; // sorted by code unit
    template<typename Wire> void fields(Wire& wire) { wire(stores); }
    bool operator==(Schema const&) const = default;
};

namespace ask {

// The databases there are, by name, with their versions.
struct Databases {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Databases const&) const = default;
};
// A request to open or to delete a database, at the end of that database's
// queue. Its number; Told::Front says that its turn has come.
struct Queue {
    std::u16string name;
    template<typename Wire> void fields(Wire& wire) { wire(name); }
    bool operator==(Queue const&) const = default;
};
// It is over: the next in the queue goes.
struct Unqueue {
    std::uint64_t request = 0;
    template<typename Wire> void fields(Wire& wire) { wire(request); }
    bool operator==(Unqueue const&) const = default;
};
// A connection to the database of a request whose turn it is, for the version
// asked for or the one it has.
struct Connect {
    std::uint64_t request = 0;
    std::optional<std::uint64_t> version;
    template<typename Wire> void fields(Wire& wire) { wire(request, version); }
    bool operator==(Connect const&) const = default;
};
// Every other connection to it hears that the version is to change.
struct TellOthers {
    std::uint64_t request = 0;
    std::uint64_t connection = 0; // the asker's own, or 0
    std::uint64_t old_version = 0;
    std::optional<std::uint64_t> new_version;
    template<typename Wire> void fields(Wire& wire) { wire(request, connection, old_version, new_version); }
    bool operator==(TellOthers const&) const = default;
};
// Whether any other is open still. If one is, Told::Closed says when one has
// closed, and this is asked again.
struct OthersOpen {
    std::uint64_t request = 0;
    std::uint64_t connection = 0;
    template<typename Wire> void fields(Wire& wire) { wire(request, connection); }
    bool operator==(OthersOpen const&) const = default;
};
// The version the request's database has; 0 for one that does not exist.
struct VersionOf {
    std::uint64_t request = 0;
    template<typename Wire> void fields(Wire& wire) { wire(request); }
    bool operator==(VersionOf const&) const = default;
};
struct Erase {
    std::uint64_t request = 0;
    template<typename Wire> void fields(Wire& wire) { wire(request); }
    bool operator==(Erase const&) const = default;
};
// Closed once its transactions are over.
struct Close {
    std::uint64_t connection = 0;
    template<typename Wire> void fields(Wire& wire) { wire(connection); }
    bool operator==(Close const&) const = default;
};
// The upgrade transaction of a request's new connection, started at once.
struct Upgrade {
    std::uint64_t request = 0;
    std::uint64_t connection = 0;
    std::uint64_t version = 0;
    template<typename Wire> void fields(Wire& wire) { wire(request, connection, version); }
    bool operator==(Upgrade const&) const = default;
};
// Any other transaction; Told::MayStart says when it has started.
struct Begin {
    std::uint64_t connection = 0;
    bool writes = false;
    std::vector<std::u16string> scope;
    template<typename Wire> void fields(Wire& wire) { wire(connection, writes, scope); }
    bool operator==(Begin const&) const = default;
};
// Committed, or everything it did undone.
struct Finish {
    std::uint64_t transaction = 0;
    bool commit = false;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, commit); }
    bool operator==(Finish const&) const = default;
};

// An upgrade's: the schema changed.
struct CreateStore {
    std::uint64_t transaction = 0;
    std::u16string name;
    KeyPath key_path;
    bool auto_increment = false;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, name, key_path, auto_increment); }
    bool operator==(CreateStore const&) const = default;
};
struct DeleteStore {
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, store); }
    bool operator==(DeleteStore const&) const = default;
};
struct CreateIndex {
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    std::u16string name;
    KeyPath key_path;
    bool unique = false;
    bool multi_entry = false;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, store, name, key_path, unique, multi_entry); }
    bool operator==(CreateIndex const&) const = default;
};
struct DeleteIndex {
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    std::uint64_t index = 0;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, store, index); }
    bool operator==(DeleteIndex const&) const = default;
};
// A store's new name, or one of its indexes'.
struct Rename {
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    std::optional<std::uint64_t> index;
    std::u16string name;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, store, index, name); }
    bool operator==(Rename const&) const = default;
};
// The keys a new index has for the records its store had already. False where
// a unique one would hold a key twice.
struct FillIndex {
    struct Of {
        Key primary;
        std::vector<Key> keys;
        template<typename Wire> void fields(Wire& wire) { wire(primary, keys); }
        bool operator==(Of const&) const = default;
    };
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    std::uint64_t index = 0;
    std::vector<Of> records;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, store, index, records); }
    bool operator==(FillIndex const&) const = default;
};

// The records.
struct GenerateKey {
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, store); }
    bool operator==(GenerateKey const&) const = default;
};
struct Put {
    struct IndexKeysOf {
        std::uint64_t index = 0;
        std::vector<Key> keys;
        template<typename Wire> void fields(Wire& wire) { wire(index, keys); }
        bool operator==(IndexKeysOf const&) const = default;
    };
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    Key key;
    bool generated = false; // the key is the one GenerateKey gave just before
    bool no_overwrite = false;
    Bytes value;
    std::vector<IndexKeysOf> index_keys;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, store, key, generated, no_overwrite, value, index_keys); }
    bool operator==(Put const&) const = default;
};
// The records of a range deleted; every one for a range without bounds.
struct Delete {
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    KeyRange range;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, store, range); }
    bool operator==(Delete const&) const = default;
};
struct Read {
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    std::optional<std::uint64_t> index;
    KeyRange range;
    Direction direction = Direction::Next;
    std::uint32_t count = 0; // 0: all there are
    bool values = false;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(transaction, store, index, range);
        wire.word(direction, Direction::PrevUnique);
        wire(count, values);
    }
    bool operator==(Read const&) const = default;
};
struct Count {
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    std::optional<std::uint64_t> index;
    KeyRange range;
    template<typename Wire> void fields(Wire& wire) { wire(transaction, store, index, range); }
    bool operator==(Count const&) const = default;
};
// The record a cursor goes to, `steps` on from where it is (section 7.4.3).
struct Step {
    std::uint64_t transaction = 0;
    std::uint64_t store = 0;
    std::optional<std::uint64_t> index;
    KeyRange range;
    Direction direction = Direction::Next;
    std::optional<Key> position;
    std::optional<Key> store_position;
    std::optional<Key> target;
    std::optional<Key> target_primary;
    std::uint32_t steps = 1;
    bool values = false;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(transaction, store, index, range);
        wire.word(direction, Direction::PrevUnique);
        wire(position, store_position, target, target_primary, steps, values);
    }
    bool operator==(Step const&) const = default;
};

using Question = std::variant<Databases, Queue, Unqueue, Connect, TellOthers, OthersOpen, VersionOf, Erase, Close, Upgrade, Begin, Finish, CreateStore,
    DeleteStore, CreateIndex, DeleteIndex, Rename, FillIndex, GenerateKey, Put, Delete, Read, Count, Step>;

// The question could not be read, or asks for what may not be.
struct Refused {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Refused const&) const = default;
};
struct Done {
    template<typename Wire> void fields(Wire&) { }
    bool operator==(Done const&) const = default;
};
// The number of what was made, or how many there are, or a version.
struct Number {
    std::uint64_t number = 0;
    template<typename Wire> void fields(Wire& wire) { wire(number); }
    bool operator==(Number const&) const = default;
};
struct Yes {
    bool yes = false;
    template<typename Wire> void fields(Wire& wire) { wire(yes); }
    bool operator==(Yes const&) const = default;
};
struct Names {
    struct One {
        std::u16string name;
        std::uint64_t version = 0;
        template<typename Wire> void fields(Wire& wire) { wire(name, version); }
        bool operator==(One const&) const = default;
    };
    std::vector<One> databases;
    template<typename Wire> void fields(Wire& wire) { wire(databases); }
    bool operator==(Names const&) const = default;
};
struct Connected {
    std::uint64_t connection = 0; // 0: the database has a later version than was asked for
    std::uint64_t old_version = 0;
    std::uint64_t version = 0;
    Schema schema;
    template<typename Wire> void fields(Wire& wire) { wire(connection, old_version, version, schema); }
    bool operator==(Connected const&) const = default;
};
struct Generated {
    std::optional<double> key; // nothing: there are no more
    template<typename Wire> void fields(Wire& wire) { wire(key); }
    bool operator==(Generated const&) const = default;
};
struct PutWent {
    enum class How : std::uint8_t { Stored, KeyExists, NotUnique };
    How how = How::Stored;
    template<typename Wire> void fields(Wire& wire) { wire.word(how, How::NotUnique); }
    bool operator==(PutWent const&) const = default;
};
struct Records {
    struct One {
        Key key; // the record's, or its index key
        Key primary; // the record's
        std::optional<Bytes> value; // where values were asked for
        template<typename Wire> void fields(Wire& wire) { wire(key, primary, value); }
        bool operator==(One const&) const = default;
    };
    std::vector<One> records;
    template<typename Wire> void fields(Wire& wire) { wire(records); }
    bool operator==(Records const&) const = default;
};

using Answer = std::variant<Refused, Done, Number, Yes, Names, Connected, Generated, PutWent, Records>;

}

// What a realm is told without having asked, on any thread and while the
// databases are locked: it is to be passed on and nothing more.
struct Told {
    enum class What : std::uint8_t {
        Front, // a request's turn has come
        Closed, // another connection to a request's database has closed
        VersionChange, // somebody wants a connection's database at another version, or gone
        MayStart, // a transaction has started
    };
    What what = What::Front;
    std::uint64_t number = 0; // of the request, the connection or the transaction
    std::uint64_t old_version = 0;
    std::optional<std::uint64_t> new_version;
    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(what, What::MayStart);
        wire(number, old_version, new_version);
    }
    bool operator==(Told const&) const = default;
};

// One realm's work with the databases. With its end what it had not committed
// is undone, its connections close and its requests leave the queue.
class Session {
public:
    virtual ~Session() = default;
    virtual ask::Answer ask(ask::Question const& question) = 0;
};

// An origin's databases, shared by its realms on any thread.
class Databases {
public:
    virtual ~Databases() = default;
    virtual std::unique_ptr<Session> begin_session(std::function<void(Told const&)> tell) = 0;
};

// The databases themselves, where they are kept.
std::shared_ptr<Databases> databases_of(std::shared_ptr<Storage> storage);

}
