#include "ui/PageNews.h"

#include <utility>

namespace sashfold::ui::news {

namespace {

template<std::size_t Index = 0> std::optional<PageNews> decode_kind(std::size_t kind, WireReader& reader)
{
    if constexpr (Index == std::variant_size_v<PageNews>) {
        return std::nullopt;
    } else {
        if (kind != Index)
            return decode_kind<Index + 1>(kind, reader);
        std::variant_alternative_t<Index, PageNews> message;
        reader(message);
        return reader.whole() ? std::optional<PageNews>(std::move(message)) : std::nullopt;
    }
}

}

std::vector<std::uint8_t> encode(PageNews const& news)
{
    static_assert(std::variant_size_v<PageNews> <= 256);
    WireWriter writer;
    writer(static_cast<std::uint8_t>(news.index()));
    std::visit([&writer](auto const& message) { writer(message); }, news);
    return writer.take();
}

std::optional<PageNews> decode(std::uint8_t const* bytes, std::size_t size)
{
    WireReader reader(bytes, size);
    std::uint8_t kind = 0;
    reader(kind);
    return reader.good() ? decode_kind(kind, reader) : std::nullopt;
}

}
