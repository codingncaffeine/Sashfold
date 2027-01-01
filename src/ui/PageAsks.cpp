#include "ui/PageAsks.h"

namespace sashfold::ui::asks {

std::vector<std::uint8_t> encode(PageAsk const& ask) { return encode_one_of(ask); }
std::optional<PageAsk> decode(std::uint8_t const* bytes, std::size_t size) { return decode_one_of<PageAsk>(bytes, size); }

}
