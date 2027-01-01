// An origin's databases as a page reaches them: questions and answers as
// bytes, what one realm's work is to another's, and what is refused.

#include "Test.h"

#include "ui/DatabasesDoor.h"

#include <algorithm>
#include <limits>

using namespace sashfold;
using namespace sashfold::idb;

namespace {

template<typename OneOf> void there_and_back(std::vector<OneOf> const& all)
{
    CHECK_EQ(all.size(), std::variant_size_v<OneOf>); // a new one is to be here too
    for (std::size_t i = 0; i < all.size(); ++i) {
        CHECK_EQ(all[i].index(), i);
        std::vector<std::uint8_t> bytes = encode_one_of(all[i]);
        CHECK(decode_one_of<OneOf>(bytes.data(), bytes.size()) == all[i]);
        for (std::size_t size = 0; size < bytes.size(); ++size)
            CHECK(!decode_one_of<OneOf>(bytes.data(), size));
        for (std::size_t at = 0; at < bytes.size(); ++at) {
            for (std::uint8_t const value : { std::uint8_t { 0 }, std::uint8_t { 0x7f }, std::uint8_t { 0xff } }) {
                std::vector<std::uint8_t> changed = bytes;
                changed[at] = value;
                (void)decode_one_of<OneOf>(changed.data(), changed.size()); // (the sanitizers watch)
            }
        }
        bytes.push_back(0);
        CHECK(!decode_one_of<OneOf>(bytes.data(), bytes.size()));
    }
}

struct Realm {
    std::vector<Told> told;
    std::unique_ptr<Session> session;
    explicit Realm(std::shared_ptr<Databases> const& databases)
        : session(databases->begin_session([this](Told const& one) { told.push_back(one); }))
    {
    }
    template<typename Wanted> Wanted ask(ask::Question const& question)
    {
        ask::Answer answer = session->ask(question);
        CHECK(std::holds_alternative<Wanted>(answer));
        Wanted* const wanted = std::get_if<Wanted>(&answer);
        return wanted != nullptr ? std::move(*wanted) : Wanted {};
    }
    bool refused(ask::Question const& question) { return std::holds_alternative<ask::Refused>(session->ask(question)); }
    bool heard(Told::What what, std::uint64_t number) const
    {
        return std::any_of(told.begin(), told.end(), [&](Told const& one) { return one.what == what && one.number == number; });
    }
};

Key number(double value) { return Key::from_number(value); }

void work(std::shared_ptr<Storage> const& storage)
{
    std::shared_ptr<Databases> const databases = ui::databases::asking_databases(databases_of(storage));
    Realm page(databases);

    // A database made, with a store and an index.
    std::uint64_t const request = page.ask<ask::Number>(ask::Queue { u"notes" }).number;
    CHECK(page.heard(Told::What::Front, request));
    ask::Connected const made = page.ask<ask::Connected>(ask::Connect { request, 3 });
    CHECK(made.connection != 0 && made.old_version == 0 && made.version == 3 && made.schema.stores.empty());
    CHECK(!page.ask<ask::Yes>(ask::OthersOpen { request, made.connection }).yes);
    CHECK(page.refused(ask::Upgrade { request, made.connection, 0 }));
    std::uint64_t const upgrade = page.ask<ask::Number>(ask::Upgrade { request, made.connection, 3 }).number;
    std::uint64_t const store = page.ask<ask::Number>(ask::CreateStore { upgrade, u"lines", {}, true }).number;
    CHECK(page.refused(ask::CreateStore { upgrade, u"lines", {}, false }));
    std::uint64_t const index
        = page.ask<ask::Number>(ask::CreateIndex { upgrade, store, u"by word", { KeyPath::Kind::String, { u"word" } }, true, false }).number;
    page.ask<ask::Done>(ask::Finish { upgrade, true });
    page.ask<ask::Done>(ask::Unqueue { request });

    // Records written and read.
    std::uint64_t const writing = page.ask<ask::Number>(ask::Begin { made.connection, true, { u"lines" } }).number;
    CHECK(page.heard(Told::What::MayStart, writing));
    for (int i = 1; i <= 3; ++i) {
        CHECK(page.ask<ask::Generated>(ask::GenerateKey { writing, store }).key == double(i));
        ask::Put const put { writing, store, number(i), true, true, { std::uint8_t(i) }, { { index, { number(10 - i) } } } };
        CHECK(page.ask<ask::PutWent>(put).how == ask::PutWent::How::Stored);
    }
    // One refused leaves the generator where it was.
    CHECK(page.ask<ask::Generated>(ask::GenerateKey { writing, store }).key == 4.0);
    CHECK(page.ask<ask::PutWent>(ask::Put { writing, store, number(4), true, true, {}, { { index, { number(9) } } } }).how == ask::PutWent::How::NotUnique);
    CHECK(page.ask<ask::PutWent>(ask::Put { writing, store, number(2), false, true, {}, {} }).how == ask::PutWent::How::KeyExists);
    CHECK(page.ask<ask::Generated>(ask::GenerateKey { writing, store }).key == 4.0);
    CHECK_EQ(page.ask<ask::Number>(ask::Count { writing, store, index, {} }).number, 3u);
    ask::Records const backward = page.ask<ask::Records>(ask::Read { writing, store, index, {}, Direction::Prev, 2, true });
    CHECK(backward.records.size() == 2 && backward.records.front().primary == number(1) && backward.records.front().value == Bytes { 1 });
    ask::Records const second
        = page.ask<ask::Records>(ask::Step { writing, store, std::nullopt, {}, Direction::Next, number(1), {}, {}, {}, 2, false });
    CHECK(second.records.size() == 1 && second.records.front().key == number(3) && !second.records.front().value);

    // Another realm waits for its turn, and is given nothing before it.
    auto other = std::make_unique<Realm>(databases);
    std::uint64_t const again = other->ask<ask::Number>(ask::Queue { u"notes" }).number;
    ask::Connected const joined = other->ask<ask::Connected>(ask::Connect { again, std::nullopt });
    CHECK(joined.version == 3 && joined.schema.stores.at(store).indexes.at(index).unique);
    other->ask<ask::Done>(ask::Unqueue { again });
    std::uint64_t const reading = other->ask<ask::Number>(ask::Begin { joined.connection, false, { u"lines" } }).number;
    CHECK(!other->heard(Told::What::MayStart, reading));
    CHECK(other->refused(ask::Count { reading, store, {}, {} }));
    CHECK(other->refused(ask::Count { writing, store, {}, {} })); // the first one's
    CHECK(other->refused(ask::Finish { writing, false }));
    page.ask<ask::Done>(ask::Finish { writing, true });
    CHECK(other->heard(Told::What::MayStart, reading));
    CHECK_EQ(other->ask<ask::Number>(ask::Count { reading, store, {}, {} }).number, 3u);
    CHECK(other->refused(ask::Put { reading, store, number(9), false, false, {}, {} }));
    CHECK(other->refused(ask::Delete { reading, store, {} }));
    CHECK(other->refused(ask::CreateStore { reading, u"more", {}, false }));
    std::uint64_t const nowhere = other->ask<ask::Number>(ask::Begin { joined.connection, false, { u"elsewhere" } }).number;
    CHECK(other->refused(ask::Count { nowhere, store, {}, {} })); // outside its scope
    other->ask<ask::Done>(ask::Finish { nowhere, true });
    other->ask<ask::Done>(ask::Finish { reading, true });

    // What is given up is undone.
    std::uint64_t const regretted = page.ask<ask::Number>(ask::Begin { made.connection, true, { u"lines" } }).number;
    page.ask<ask::Done>(ask::Delete { regretted, store, {} });
    CHECK_EQ(page.ask<ask::Number>(ask::Count { regretted, store, {}, {} }).number, 0u);
    page.ask<ask::Done>(ask::Finish { regretted, false });
    // And so is what a realm that ends was in the middle of.
    std::uint64_t const cut_short = other->ask<ask::Number>(ask::Begin { joined.connection, true, { u"lines" } }).number;
    other->ask<ask::Done>(ask::Delete { cut_short, store, {} });

    // To delete the database, the others are told, and waited for.
    std::uint64_t const deletion = page.ask<ask::Number>(ask::Queue { u"notes" }).number;
    CHECK_EQ(page.ask<ask::Number>(ask::VersionOf { deletion }).number, 3u);
    page.ask<ask::Done>(ask::TellOthers { deletion, made.connection, 3, std::nullopt });
    CHECK(other->heard(Told::What::VersionChange, joined.connection));
    CHECK(!page.heard(Told::What::VersionChange, made.connection));
    CHECK(page.refused(ask::Erase { deletion }));
    page.ask<ask::Done>(ask::Close { made.connection });
    CHECK(page.refused(ask::Begin { made.connection, false, { u"lines" } }));
    CHECK(page.ask<ask::Yes>(ask::OthersOpen { deletion, 0 }).yes);
    CHECK(!page.heard(Told::What::Closed, deletion));
    other.reset();
    CHECK(page.heard(Told::What::Closed, deletion));
    CHECK(!page.ask<ask::Yes>(ask::OthersOpen { deletion, 0 }).yes);
    {
        std::lock_guard<std::mutex> const lock(storage->mutex());
        CHECK_EQ(storage->database(u"notes").state.store(store)->records.size(), 3u);
    }
    // A request that is not at the front may do nothing yet.
    std::uint64_t const later = page.ask<ask::Number>(ask::Queue { u"notes" }).number;
    CHECK(page.refused(ask::Connect { later, std::nullopt }));
    CHECK(page.refused(ask::Erase { later }));
    page.ask<ask::Done>(ask::Erase { deletion });
    page.ask<ask::Done>(ask::Unqueue { deletion });
    CHECK(page.heard(Told::What::Front, later));
    CHECK_EQ(page.ask<ask::Number>(ask::VersionOf { later }).number, 0u);
    CHECK(page.ask<ask::Names>(ask::Databases {}).databases.empty());
}

Key nested(int depth)
{
    Key key = number(1);
    for (int i = 0; i < depth; ++i) {
        std::vector<Key> one;
        one.push_back(std::move(key));
        key = Key::from_array(std::move(one));
    }
    return key;
}

bool crosses(Key const& key)
{
    std::vector<std::uint8_t> const bytes = encode_one_of(ask::Question { ask::Delete { 1, 2, KeyRange::only(key) } });
    return decode_one_of<ask::Question>(bytes.data(), bytes.size()).has_value();
}

}

int main()
{
    Key const mixed = Key::from_array({ number(-1.5), Key::from_date(9), Key::from_string(u"\u00e9\xd800"), Key::from_binary({ 0, 255 }), Key::from_array({}) });
    KeyPath const path { KeyPath::Kind::Array, { u"a.b", u"" } };
    KeyRange const range { mixed, std::nullopt, true, false };
    there_and_back<ask::Question>({ ask::Databases {}, ask::Queue { u"n" }, ask::Unqueue { 1 }, ask::Connect { 1, 2 }, ask::TellOthers { 1, 2, 3, 4 },
        ask::OthersOpen { 1, 2 }, ask::VersionOf { 1 }, ask::Erase { 1 }, ask::Close { 1 }, ask::Upgrade { 1, 2, 3 }, ask::Begin { 1, true, { u"a", u"b" } },
        ask::Finish { 1, true }, ask::CreateStore { 1, u"s", path, true }, ask::DeleteStore { 1, 2 }, ask::CreateIndex { 1, 2, u"i", path, true, true },
        ask::DeleteIndex { 1, 2, 3 }, ask::Rename { 1, 2, 3, u"n" }, ask::FillIndex { 1, 2, 3, { { mixed, { mixed, number(1) } } } }, ask::GenerateKey { 1, 2 },
        ask::Put { 1, 2, mixed, true, true, { 1, 2 }, { { 3, { mixed } } } }, ask::Delete { 1, 2, range },
        ask::Read { 1, 2, 3, range, Direction::PrevUnique, 4, true }, ask::Count { 1, 2, std::nullopt, range },
        ask::Step { 1, 2, 3, range, Direction::Prev, mixed, mixed, mixed, mixed, 5, true } });
    there_and_back<ask::Answer>({ ask::Refused {}, ask::Done {}, ask::Number { 1 }, ask::Yes { true }, ask::Names { { { u"n", 2 } } },
        ask::Connected { 1, 2, 3, { { { 4, { 4, u"s", path, true, { { 5, { 5, u"i", path, true, false } } } } } } } }, ask::Generated { 2.5 },
        ask::PutWent { ask::PutWent::How::NotUnique }, ask::Records { { { mixed, number(1), Bytes { 1 } }, { mixed, mixed, std::nullopt } } } });
    CHECK(crosses(nested(2000)));
    CHECK(!crosses(nested(2500)));
    CHECK(!crosses(number(std::numeric_limits<double>::quiet_NaN())));
    work(std::make_shared<Storage>());
    return sashfold::test::report("test_databases_door");
}
