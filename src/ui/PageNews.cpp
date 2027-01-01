#include "ui/PageNews.h"

namespace sashfold::ui::news {

bool is_for_own_pages(PageNews const& news)
{
    if (auto const* const place = std::get_if<Place>(&news))
        return place->what != Place::What::Downloads;
    return std::holds_alternative<ThemePresets>(news) || std::holds_alternative<FilterLists>(news) || std::holds_alternative<UpdatesAvailable>(news)
        || std::holds_alternative<UpdateNotice>(news) || std::holds_alternative<SystemLanguages>(news) || std::holds_alternative<ProxyWords>(news);
}

std::vector<std::uint8_t> encode(PageNews const& news) { return encode_one_of(news); }
std::optional<PageNews> decode(std::uint8_t const* bytes, std::size_t size) { return decode_one_of<PageNews>(bytes, size); }

}
