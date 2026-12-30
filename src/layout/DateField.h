#pragma once

// A date or time input as it is shown and typed in: not as the text of its
// value but part by part — "12/29/2026, 02:05 PM" — one part of it the one
// the keys go to. The value is made of the parts once each has its number,
// and is empty until then (HTML §4.10.5.1.7 to 11 leave the look to the
// browser).

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::layout {

enum class DatePart : std::uint8_t { Month, Day, Year, Week, Hour, Minute, Second, Half };

struct DateParts {
    // By DatePart; -1 for one not filled in. The hour is 1 to 12 and Half 0
    // for AM and 1 for PM.
    std::array<int, 8> numbers { -1, -1, -1, -1, -1, -1, -1, -1 };
    int milliseconds = 0; // kept as they came: no part shows them

    int& operator[](DatePart part) { return numbers[static_cast<std::size_t>(part)]; }
    int operator[](DatePart part) const { return numbers[static_cast<std::size_t>(part)]; }
    bool operator==(DateParts const&) const = default;
};

// The state of a field being typed in: its parts, the one the keys go to
// (counted among those shown), and the digits typed in that one so far.
struct DateEdit {
    DateParts parts;
    std::size_t at = 0;
    std::string typed;
};

// The field from its start to its end: a part, or the text between two.
struct DatePiece {
    std::string text;
    std::optional<DatePart> part;
};

DateParts date_parts_of(std::string const& type, std::string_view value);
// The parts `type` is made of, in the order they stand.
std::vector<DatePart> date_parts_shown(std::string const& type, bool seconds);
std::vector<DatePiece> date_pieces(std::string const& type, bool seconds, DateParts const& parts);
// The value the parts make: empty while one is missing, or when there is no
// such day.
std::string date_value_of(std::string const& type, bool seconds, DateParts const& parts);
// The least and the greatest number a part takes.
std::pair<int, int> date_part_range(DatePart part);
bool date_parts_empty(DateParts const& parts);

}
