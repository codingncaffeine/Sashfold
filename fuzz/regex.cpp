// libFuzzer harness for regular expressions, which a page writes and runs
// over text of its choosing: the first byte is the flags, the text up to a
// line break the pattern, and the rest what it is matched against, under a
// small step budget.

#include "js/Regex.h"

#include <cstddef>
#include <cstdint>
#include <string>

using sashfold::js::Regex;
using sashfold::js::RegexFlags;

extern "C" int LLVMFuzzerTestOneInput(std::uint8_t const* data, std::size_t size)
{
    if (size == 0)
        return 0;
    Regex::set_step_budget(20000);
    std::u16string flags;
    std::uint8_t const bits = data[0];
    for (int i = 0; i < 6; ++i) {
        if (bits & (1 << i))
            flags.push_back(u"gimsyd"[i]);
    }
    if (bits & 64)
        flags.push_back(u'u');
    else if (bits & 128)
        flags.push_back(u'v');
    // Two bytes above 0x7f are one unit, so that surrogates are met.
    std::u16string text;
    for (std::size_t i = 1; i < size; ++i) {
        if (data[i] > 0x7f && i + 1 < size) {
            text.push_back(static_cast<char16_t>(data[i] << 8 | data[i + 1]));
            ++i;
        } else {
            text.push_back(data[i]);
        }
    }
    std::size_t const end = text.find(u'\n');
    std::u16string const pattern = text.substr(0, end);
    std::u16string const input = end == std::u16string::npos ? text : text.substr(end + 1);
    Regex::CompileError error;
    std::optional<Regex> const regex = Regex::compile(pattern, *RegexFlags::parse(flags), &error);
    if (!regex)
        return 0;
    (void)regex->group_names();
    (void)regex->exec(input, 0);
    (void)regex->exec(input, input.size());
    return 0;
}
