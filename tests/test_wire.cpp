#include "Test.h"

#include "core/Wire.h"

#include <cmath>
#include <limits>

// What crosses as bytes comes back as it was, and bytes that were cut short,
// run on or say what cannot be are refused.

using namespace sashfold;

namespace {

enum class Kind : std::uint8_t { One, Two, Three };

struct Inner {
    std::string name;
    std::optional<std::int32_t> number;
    template<typename Wire> void fields(Wire& wire) { wire(name, number); }
    bool operator==(Inner const&) const = default;
};
struct Outer {
    bool flag = false;
    std::int64_t far = 0;
    double exact = 0;
    float less = 0;
    Kind kind = Kind::One;
    std::vector<Inner> list;
    std::map<std::string, bool> sites;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(flag, far, exact, less);
        wire.word(kind, Kind::Three);
        wire(list, sites);
    }
    bool operator==(Outer const&) const = default;
};

template<typename Value> std::optional<Value> read(std::vector<std::uint8_t> const& bytes)
{
    WireReader reader(bytes.data(), bytes.size());
    Value value;
    reader(value);
    return reader.whole() ? std::optional(std::move(value)) : std::nullopt;
}

}

int main()
{
    Outer const sent { true, std::numeric_limits<std::int64_t>::min(), 0.1, -3.5f, Kind::Three,
        { { "a", -7 }, { std::string("zero\0inside", 11), std::nullopt } }, { { "https://example.org", true }, { "", false } } };
    WireWriter writer;
    writer(sent);
    std::vector<std::uint8_t> const bytes = writer.take();
    CHECK(read<Outer>(bytes) == sent);

    // Cut anywhere, it is refused; and with a byte too many.
    for (std::size_t size = 0; size < bytes.size(); ++size)
        CHECK(!read<Outer>({ bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(size) }));
    std::vector<std::uint8_t> longer = bytes;
    longer.push_back(0);
    CHECK(!read<Outer>(longer));

    // Any one byte changed gives something or nothing, and never more than is there.
    for (std::size_t at = 0; at < bytes.size(); ++at) {
        for (int const to : { 0, 1, 2, 127, 255 }) {
            std::vector<std::uint8_t> changed = bytes;
            changed[at] = static_cast<std::uint8_t>(to);
            if (std::optional<Outer> const got = read<Outer>(changed))
                CHECK(got->list.size() <= bytes.size() && got->sites.size() <= bytes.size());
        }
    }

    CHECK(!read<std::string>({ 255, 255, 255, 255, 'a' })); // a length nobody has
    CHECK(!read<std::vector<std::string>>({ 255, 255, 255, 255 }));
    CHECK(!read<bool>({ 2 }));
    std::vector<std::uint8_t> const twice { 2, 0, 0, 0, 1, 0, 0, 0, 'k', 1, 1, 0, 0, 0, 'k', 0 };
    CHECK(!(read<std::map<std::string, bool>>(twice)));

    return sashfold::test::report("test_wire");
}
