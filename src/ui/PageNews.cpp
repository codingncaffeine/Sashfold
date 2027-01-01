#include "ui/PageNews.h"

namespace sashfold::ui::news {

std::vector<std::uint8_t> encode(PageNews const& news) { return encode_one_of(news); }
std::optional<PageNews> decode(std::uint8_t const* bytes, std::size_t size) { return decode_one_of<PageNews>(bytes, size); }

}
