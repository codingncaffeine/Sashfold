#include "ui/ChosenFiles.h"

#include <utility>

namespace sashfold::ui::chosen {

File Given::give(dom::forms::ChosenFile const& file, By by)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::uint64_t& number = m_numbers[{ file.file ? file.file->path() : std::string(), file.size, file.modified }];
    if (number == 0) {
        m_files.push_back({ file.file });
        number = m_files.size();
    }
    if (by == By::Drop)
        m_files[static_cast<std::size_t>(number - 1)].dropped = true;
    return { number, file.name, file.size, file.modified, file.type, file.relative };
}

platform::FileAtHand::Opening Given::open(std::uint64_t number, platform::FileAtHand::As as) const
{
    std::shared_ptr<platform::FileAtHand const> file;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (number == 0 || number > m_files.size())
            return {};
        file = m_files[static_cast<std::size_t>(number - 1)].file;
    }
    return file ? file->open(as) : platform::FileAtHand::Opening {};
}

std::string Given::dropped(std::uint64_t number) const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (number == 0 || number > m_files.size())
        return {};
    One const& one = m_files[static_cast<std::size_t>(number - 1)];
    return one.dropped && one.file ? one.file->path() : std::string();
}

namespace {

class GivenFile final : public platform::FileAtHand {
public:
    GivenFile(std::shared_ptr<Opener const> given, std::uint64_t its_number)
        : number(its_number)
        , m_given(std::move(given))
    {
    }
    Opening open(As as) const override { return m_given->open(number, as); }
    std::uint64_t const number;

private:
    std::shared_ptr<Opener const> const m_given;
};

}

dom::forms::ChosenFile taken(File told, std::shared_ptr<Opener const> given)
{
    dom::forms::ChosenFile file;
    file.file = std::make_shared<GivenFile>(std::move(given), told.number);
    file.name = std::move(told.name);
    file.size = told.size;
    file.modified = told.modified;
    file.type = std::move(told.type);
    file.relative = std::move(told.relative);
    return file;
}

std::uint64_t number_of(platform::FileAtHand const& file)
{
    auto const* const given = dynamic_cast<GivenFile const*>(&file);
    return given ? given->number : 0;
}

bool same(dom::forms::ChosenFile const& a, dom::forms::ChosenFile const& b)
{
    if (!a.file || !b.file)
        return a.file == b.file && a.bytes == b.bytes;
    return number_of(*a.file) == number_of(*b.file) && a.file->path() == b.file->path() && a.relative == b.relative && a.size == b.size && a.modified == b.modified;
}

}
