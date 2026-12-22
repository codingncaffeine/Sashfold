#pragma once

// std::from_chars for a double, where the system's C++ library has it. The
// one macOS ships gained it only in macOS 26, and a binary that calls it
// starts on nothing older; there strtod stands in, held to from_chars's
// rules — no leading plus or space, the value left alone when it is out of
// range. strtod rounds correctly too, and nothing here sets a locale, so
// the decimal point is the "C" one.

#include <charconv>
#ifdef __APPLE__
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <string>
#endif

namespace sashfold {

inline std::from_chars_result parse_double(char const* first, char const* last, double& value)
{
#ifdef __APPLE__
    if (first == last || !((*first >= '0' && *first <= '9') || *first == '-' || *first == '.'))
        return { first, std::errc::invalid_argument };
    std::string const text(first, last);
    errno = 0;
    char* end = nullptr;
    double const parsed = std::strtod(text.c_str(), &end);
    if (end == text.c_str())
        return { first, std::errc::invalid_argument };
    char const* const stop = first + (end - text.c_str());
    // ERANGE alone is not the signal: a denormal raises it and is the
    // right answer.
    if (errno == ERANGE && (parsed == 0 || std::isinf(parsed)))
        return { stop, std::errc::result_out_of_range };
    value = parsed;
    return { stop, std::errc {} };
#else
    return std::from_chars(first, last, value);
#endif
}

}
