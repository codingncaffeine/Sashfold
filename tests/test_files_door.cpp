// The files a site's scripts keep, as a page reaches them: every question and
// answer as bytes, over files in memory and on the disk.

#include "Test.h"

#include "ui/FilesDoor.h"

#include <filesystem>
#include <numeric>

using namespace sashfold;
using namespace sashfold::ui;

namespace {

template<typename OneOf> void there_and_back(std::vector<OneOf> const& all)
{
    CHECK_EQ(all.size(), std::variant_size_v<OneOf>);
    for (std::size_t i = 0; i < all.size(); ++i) {
        CHECK_EQ(all[i].index(), i);
        std::vector<std::uint8_t> bytes = encode_one_of(all[i]);
        CHECK(decode_one_of<OneOf>(bytes.data(), bytes.size()) == all[i]);
        for (std::size_t size = 0; size < bytes.size(); ++size)
            CHECK(!decode_one_of<OneOf>(bytes.data(), size));
        bytes.push_back(0);
        CHECK(!decode_one_of<OneOf>(bytes.data(), bytes.size()));
    }
}

files::Answer asked(files::Connection& connection, files::Question const& question)
{
    std::vector<std::uint8_t> const bytes = connection.answer(encode_one_of(question)).bytes;
    std::optional<files::Answer> const answer = decode_one_of<files::Answer>(bytes.data(), bytes.size());
    CHECK(answer.has_value());
    return answer.value_or(files::Refused {});
}

bool refused(files::Connection& connection, files::Question const& question)
{
    return std::holds_alternative<files::Refused>(asked(connection, question));
}

void over(std::filesystem::path const& folder)
{
    auto const kept = std::make_shared<fs::KeptStorage>(folder);
    auto connection = std::make_shared<files::Connection>(kept);
    std::shared_ptr<fs::Storage> page = files::asking_storage(connection);

    CHECK(page->create({ "notes" }, fs::Kind::Directory) == fs::Outcome::Done);
    CHECK(page->create({ "notes", "a" }, fs::Kind::File) == fs::Outcome::Done);
    CHECK(page->create({ "none", "a" }, fs::Kind::File) == fs::Outcome::NotFound);
    CHECK(page->kind({ "notes" }) == fs::Kind::Directory);
    CHECK(page->kind({ "notes", "a" }) == fs::Kind::File);
    CHECK(page->kind({ "b" }) == fs::Kind::None);
    CHECK(page->list({ "notes" }) == kept->list({ "notes" }));
    CHECK(!page->list({ "b" }));
    CHECK(!page->snapshot({ "b" }));

    // More than two messages' worth, written in one call and read in one.
    std::vector<std::uint8_t> long_one(files::part * 2 + 77);
    for (std::size_t i = 0; i < long_one.size(); ++i)
        long_one[i] = static_cast<std::uint8_t>(i * 31 + i / 4096);
    fs::Outcome outcome = fs::Outcome::Failed;
    std::shared_ptr<fs::Storage::Open> file = page->open({ "notes", "a" }, true, true, outcome);
    CHECK(file && outcome == fs::Outcome::Done);
    if (!file)
        return;
    CHECK(file->write(5, long_one) == fs::Outcome::Done);
    CHECK_EQ(file->size(), long_one.size() + 5);
    std::vector<std::uint8_t> back(long_one.size() + 100, 0xee);
    CHECK_EQ(file->read(5, back), long_one.size());
    CHECK(std::equal(long_one.begin(), long_one.end(), back.begin()));
    CHECK_EQ(back[long_one.size()], 0xee);
    CHECK_EQ(file->read(1u << 30, back), 0u);
    CHECK(file->write(fs::KeptStorage::quota + 1, long_one) == fs::Outcome::Full);
    CHECK_EQ(file->size(), long_one.size() + 5);
    CHECK(file->truncate(9) == fs::Outcome::Done);
    file->flush();
    CHECK_EQ(page->used(), 9u);
    CHECK_EQ(page->snapshot({ "notes", "a" })->size, 9u);

    // It is held until it is let go of, and that is seen by another page.
    std::shared_ptr<fs::Storage> other = files::asking_storage(std::make_shared<files::Connection>(kept));
    CHECK(!other->open({ "notes", "a" }, true, true, outcome));
    CHECK(outcome == fs::Outcome::Locked);
    CHECK(other->remove({ "notes" }, true) == fs::Outcome::Locked);
    file->abandon();
    CHECK(file->over());
    CHECK(file->commit() == fs::Outcome::Failed);
    CHECK(other->open({ "notes", "a" }, true, true, outcome) != nullptr);

    // A copy takes the file's place when it is committed and not before.
    file = other->open({ "notes", "a" }, false, false, outcome);
    std::uint8_t const word[] { 'n', 'e', 'w' };
    CHECK(file && file->write(0, word) == fs::Outcome::Done);
    CHECK_EQ(page->snapshot({ "notes", "a" })->size, 9u);
    CHECK(file && file->commit() == fs::Outcome::Done);
    CHECK_EQ(page->snapshot({ "notes", "a" })->size, 3u);
    file.reset();

    // A file as it was: opened by the window, where there are files on a
    // disk, and read through what was opened; not once it has changed.
    std::optional<fs::Storage::Snapshot> was = page->snapshot({ "notes", "a" });
    CHECK(was && (was->on_disk != nullptr) == !folder.empty());
    if (was && was->on_disk) {
        using As = platform::FileAtHand::As;
        CHECK(was->on_disk->path().empty());
        std::shared_ptr<platform::HeldFile> const open = was->on_disk->open(As::ItWas).file;
        std::uint8_t got[9] {};
        CHECK(open && open->read(0, got, sizeof got) == 3 && std::equal(std::begin(word), std::end(word), got));
        std::shared_ptr<fs::Storage::Open> const changing = page->open({ "notes", "a" }, true, true, outcome);
        CHECK(changing && changing->truncate(2) == fs::Outcome::Done);
        platform::FileAtHand::Opening const changed = was->on_disk->open(As::ItWas);
        CHECK(!changed.file && !changed.gone);
    }
    was.reset(); // (it would hold the connection)
    CHECK(asked(*connection, files::OpenAsItWas { { "b" }, 1, 1 }) == files::Answer(files::OpenedAsItWas { true }));

    // A page that goes without a word: what it had open is free again.
    std::uint64_t number = 0;
    files::Answer const answer = asked(*connection, files::Open { { "notes", "a" }, true, true });
    if (auto const* const opened = std::get_if<files::Opened>(&answer))
        number = opened->file;
    CHECK(number != 0);

    // What no page of ours would ask.
    CHECK(refused(*connection, files::Read { number, 0, files::part + 1 }));
    CHECK(refused(*connection, files::Read { number + 1, 0, 1 }));
    CHECK(refused(*connection, files::Write { 0, 0, { 1 } }));
    CHECK(refused(*connection, files::OfFile { number + 1, files::OfFile::What::Commit }));
    CHECK(asked(*connection, files::Read { number, ~std::uint64_t { 0 }, 9 }) == files::Answer(files::Bytes {}));
    CHECK(asked(*connection, files::Write { number, ~std::uint64_t { 0 }, { 1 } }) == files::Answer(files::Went { fs::Outcome::Full }));
    CHECK(asked(*connection, files::Truncate { number, ~std::uint64_t { 0 } }) == files::Answer(files::Went { fs::Outcome::Full }));
    CHECK(asked(*connection, files::Remove { {}, true }) == files::Answer(files::Went { fs::Outcome::NotFound }));
    CHECK(asked(*connection, files::KindOf { { "..", "..", "notes" } }) == files::Answer(files::KindIs { fs::Kind::None }));
    CHECK(asked(*connection, files::Create { { "../out" }, false }) == files::Answer(files::Went { fs::Outcome::Done }));
    if (!folder.empty())
        CHECK(!std::filesystem::exists(folder / "out") && !std::filesystem::exists(folder / "root" / ".." / "out"));
    std::vector<std::uint8_t> const nonsense = connection->answer({ 200, 1, 2 }).bytes;
    CHECK(decode_one_of<files::Answer>(nonsense.data(), nonsense.size()) == files::Answer(files::Refused {}));

    page.reset();
    connection.reset();
    CHECK(other->open({ "notes", "a" }, true, true, outcome) != nullptr);
}

}

int main()
{
    there_and_back<files::Question>({ files::KindOf { { "a", "b" } }, files::Create { { "a" }, true }, files::List { {} }, files::Remove { { "a" }, true },
        files::Snapshot { { "a" } }, files::Used {}, files::Open { { "a" }, true, true }, files::Read { 1, 2, 3 }, files::Write { 1, 2, { 3, 4 } },
        files::Truncate { 1, 2 }, files::OfFile { 1, files::OfFile::What::Abandon },
        files::OpenAsItWas { { "a" }, 2, 1.5 } });
    there_and_back<files::Answer>({ files::Refused {}, files::KindIs { fs::Kind::Directory }, files::Went { fs::Outcome::Full },
        files::Listed { { { { "a", true }, { "", false } } } }, files::SnapshotIs { true, 2, 1.5, true, { 1, 2 } }, files::Count { 7 },
        files::Opened { fs::Outcome::Done, 3 }, files::Bytes { { 1, 2 } }, files::OpenedAsItWas { true } });
    over({});
    std::filesystem::path const folder = std::filesystem::path("test-files-door");
    std::error_code error;
    std::filesystem::remove_all(folder, error);
    over(folder);
    std::filesystem::remove_all(folder, error);
    return sashfold::test::report("test_files_door");
}
