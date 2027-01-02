// A file held open to be read (platform/HeldFile.h): read at any place, and
// taken by its descriptor; and what a page has of the files it is given
// (ui/ChosenFiles.h).

#include "Test.h"
#include "platform/HeldFile.h"
#include "platform/MappedFile.h"
#include "ui/ChosenFiles.h"

#include <filesystem>
#include <fstream>
#include <string>

#if !defined(_WIN32)
#include <unistd.h>
#endif

using namespace sashfold;

namespace {

std::string read(platform::HeldFile const& file, std::uint64_t offset, std::size_t count)
{
    std::string out(count, '?');
    out.resize(file.read(offset, reinterpret_cast<std::uint8_t*>(out.data()), count));
    return out;
}

void write(std::filesystem::path const& path, std::string const& text)
{
    std::ofstream(path, std::ios::binary) << text;
}

}

int main()
{
    std::filesystem::path const folder = std::filesystem::temp_directory_path() / "sashfold-test-held-file";
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    std::filesystem::path const path = folder / "a file.txt";

    // A file mapped to read (platform/MappedFile.h): all of its bytes, as
    // they are; none for what is not there, is empty, or holds too much.
    {
        std::string text(70000, 'x');
        for (std::size_t i = 0; i < text.size(); ++i)
            text[i] = static_cast<char>('a' + i % 23);
        std::filesystem::path const mapped_path = folder / "mapped.bin";
        write(mapped_path, text);
        std::shared_ptr<platform::MappedFile const> const mapped = platform::MappedFile::open(mapped_path, 1u << 20);
        CHECK(mapped != nullptr);
        if (mapped) {
            CHECK_EQ(mapped->size(), text.size());
            CHECK(std::string(reinterpret_cast<char const*>(mapped->data()), mapped->size()) == text);
        }
        CHECK(platform::MappedFile::open(mapped_path, 69999) == nullptr);
        CHECK(platform::MappedFile::open(folder / "none.bin", 1u << 20) == nullptr);
        write(folder / "empty.bin", "");
        CHECK(platform::MappedFile::open(folder / "empty.bin", 1u << 20) == nullptr);
        CHECK(platform::MappedFile::open(folder, 1u << 20) == nullptr);
    }
    write(path, "0123456789");

    std::shared_ptr<platform::HeldFile> held = platform::HeldFile::open(path);
    CHECK(held != nullptr);
    if (held) {
        CHECK_EQ(held->size(), std::uint64_t { 10 });
        CHECK_EQ(read(*held, 0, 4), std::string("0123"));
        CHECK_EQ(read(*held, 7, 10), std::string("789"));
        CHECK_EQ(read(*held, 10, 1), std::string());
        CHECK_EQ(read(*held, ~std::uint64_t { 0 } / 4, 1), std::string());
#if !defined(_WIN32)
        // Taken by its descriptor, it outlives the one it came from.
        std::shared_ptr<platform::HeldFile> const taken = platform::HeldFile::adopt(::dup(held->descriptor()));
        held.reset();
        CHECK(taken && read(*taken, 0, 4) == "0123");
#endif
    }
    CHECK(platform::HeldFile::open(folder) == nullptr);
    CHECK(platform::HeldFile::open(folder / "none") == nullptr);
    CHECK(platform::HeldFile::adopt(-1) == nullptr);

    // Given to a page: it is told a number and no path, and may have that
    // file opened and no other.
    using As = platform::FileAtHand::As;
    using By = ui::chosen::Given::By;
    auto const chosen = [](std::filesystem::path const& at) {
        dom::forms::ChosenFile file;
        file.name = at.filename().string();
        file.size = std::filesystem::file_size(at);
        file.modified = dom::forms::file_modified_seconds(at.string());
        file.file = dom::forms::file_on_disk(at.string(), file.size, file.modified);
        return file;
    };
    write(folder / "b.txt", "other");
    auto const given = std::make_shared<ui::chosen::Given>();
    ui::chosen::File const a = given->give(chosen(path), By::Input);
    ui::chosen::File const b = given->give(chosen(folder / "b.txt"), By::Drop);
    CHECK(a.number != b.number);
    CHECK(given->give(chosen(path), By::Input) == a);
    CHECK_EQ(given->dropped(a.number), std::string());
    CHECK_EQ(given->dropped(b.number), (folder / "b.txt").string());
    for (std::uint64_t const none : { std::uint64_t { 0 }, b.number + 1, ~std::uint64_t { 0 } }) {
        CHECK(!given->open(none, As::ItIsNow).file);
        CHECK_EQ(given->dropped(none), std::string());
    }
    dom::forms::ChosenFile const has = ui::chosen::taken(a, given);
    CHECK_EQ(has.file->path(), std::string());
    CHECK_EQ(ui::chosen::number_of(*has.file), a.number);
    CHECK(ui::chosen::same(has, ui::chosen::taken(a, given)) && !ui::chosen::same(has, ui::chosen::taken(b, given)));
    std::shared_ptr<platform::HeldFile> const opened = has.file->open(As::ItWas).file;
    CHECK(opened && read(*opened, 0, 99) == "0123456789");
    write(path, "changed since");
    CHECK(!has.file->open(As::ItWas).file && !has.file->open(As::ItWas).gone);
    std::shared_ptr<platform::HeldFile> const now = has.file->open(As::ItIsNow).file;
    CHECK(now && read(*now, 0, 99) == "changed since");
    std::filesystem::remove(folder / "b.txt");
    CHECK(ui::chosen::taken(b, given).file->open(As::ItWas).gone);
    std::filesystem::remove_all(folder);
    return sashfold::test::report("test_held_file");
}
