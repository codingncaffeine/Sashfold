#include "layout/DateField.h"

#include "dom/Forms.h"
#include "js/IntlData.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace sashfold::layout {

namespace {

std::string two(int number)
{
    char text[16];
    std::snprintf(text, sizeof text, "%02d", number);
    return text;
}

int number_in(std::string_view text, std::size_t from, std::size_t length)
{
    int out = 0;
    for (std::size_t i = from; i < from + length && i < text.size(); ++i) {
        if (text[i] < '0' || text[i] > '9')
            return -1;
        out = out * 10 + (text[i] - '0');
    }
    return out;
}

}

DateParts date_parts_of(std::string const& type, std::string_view value)
{
    DateParts out;
    if (std::isnan(dom::forms::value_as_number(type, value)))
        return out;
    std::string_view rest = value;
    if (type != "time") {
        // (A year may have more than four figures.)
        std::size_t const dash = rest.find('-');
        out[DatePart::Year] = number_in(rest, 0, dash);
        rest.remove_prefix(dash + 1);
        if (type == "week") {
            out[DatePart::Week] = number_in(rest, 1, 2);
            return out;
        }
        out[DatePart::Month] = number_in(rest, 0, 2);
        if (type == "month")
            return out;
        out[DatePart::Day] = number_in(rest, 3, 2);
        if (type == "date")
            return out;
        rest.remove_prefix(6);
    }
    int const hour = number_in(rest, 0, 2);
    out[DatePart::Hour] = hour % 12 == 0 ? 12 : hour % 12;
    out[DatePart::Half] = hour / 12;
    out[DatePart::Minute] = number_in(rest, 3, 2);
    out[DatePart::Second] = rest.size() >= 8 ? number_in(rest, 6, 2) : 0;
    int scale = 100;
    for (std::size_t i = 9; i < rest.size() && scale > 0; ++i, scale /= 10)
        out.milliseconds += (rest[i] - '0') * scale;
    return out;
}

std::vector<DatePart> date_parts_shown(std::string const& type, bool seconds)
{
    using enum DatePart;
    if (type == "week")
        return { Week, Year };
    if (type == "month")
        return { Month, Year };
    std::vector<DatePart> out;
    if (type != "time")
        out = { Month, Day, Year };
    if (type != "date") {
        out.insert(out.end(), { Hour, Minute });
        if (seconds)
            out.push_back(Second);
        out.push_back(Half);
    }
    return out;
}

std::vector<DatePiece> date_pieces(std::string const& type, bool seconds, DateParts const& parts)
{
    std::vector<DatePiece> out;
    if (type == "week")
        out.push_back({ "Week ", std::nullopt });
    for (DatePart const part : date_parts_shown(type, seconds)) {
        if (!out.empty() && out.back().part) {
            char const* const between = part == DatePart::Hour || type == "week" ? ", "
                : part == DatePart::Half || type == "month"                     ? " "
                : part == DatePart::Minute || part == DatePart::Second          ? ":"
                                                                                : "/";
            out.push_back({ between, std::nullopt });
        }
        int const number = parts[part];
        std::string text;
        switch (part) {
        case DatePart::Month:
            text = type == "month" ? (number < 0 ? "---------" : std::string(js::intl_data::month_long[static_cast<std::size_t>(number - 1)]))
                : number < 0       ? "mm"
                                   : two(number);
            break;
        case DatePart::Day: text = number < 0 ? "dd" : two(number); break;
        case DatePart::Year: {
            char figures[16];
            std::snprintf(figures, sizeof figures, "%04d", number);
            text = number >= 0 ? figures : type == "date" || type == "datetime-local" ? "yyyy" : "----";
            break;
        }
        case DatePart::Half: text = number < 0 ? "--" : number == 0 ? "AM" : "PM"; break;
        default: text = number < 0 ? "--" : two(number); break;
        }
        out.push_back({ std::move(text), part });
    }
    return out;
}

std::string date_value_of(std::string const& type, bool seconds, DateParts const& parts)
{
    for (DatePart const part : date_parts_shown(type, seconds)) {
        if (parts[part] < 0)
            return {};
    }
    char figures[24];
    std::string text;
    if (type != "time") {
        std::snprintf(figures, sizeof figures, "%04d", parts[DatePart::Year]);
        text = figures;
        text += type == "week" ? "-W" + two(parts[DatePart::Week]) : "-" + two(parts[DatePart::Month]);
        if (type == "date" || type == "datetime-local")
            text += "-" + two(parts[DatePart::Day]);
        if (type == "datetime-local")
            text += "T";
    }
    if (type == "time" || type == "datetime-local") {
        text += two(parts[DatePart::Hour] % 12 + 12 * parts[DatePart::Half]) + ":" + two(parts[DatePart::Minute]);
        int const second = std::max(0, parts[DatePart::Second]);
        if (second > 0 || parts.milliseconds > 0)
            text += ":" + two(second);
        if (parts.milliseconds > 0) {
            std::snprintf(figures, sizeof figures, ".%03d", parts.milliseconds);
            text += figures;
        }
    }
    return std::isnan(dom::forms::value_as_number(type, text)) ? std::string() : text;
}

std::pair<int, int> date_part_range(DatePart part)
{
    switch (part) {
    case DatePart::Month:
    case DatePart::Hour: return { 1, 12 };
    case DatePart::Day: return { 1, 31 };
    case DatePart::Year: return { 1, 275760 };
    case DatePart::Week: return { 1, 53 };
    case DatePart::Half: return { 0, 1 };
    default: return { 0, 59 };
    }
}

bool date_parts_empty(DateParts const& parts)
{
    return std::all_of(parts.numbers.begin(), parts.numbers.end(), [](int number) { return number < 0; });
}

}
