#include "ui/ChromeText.h"

#include <algorithm>
#include <utility>

namespace sashfold::ui {

std::vector<std::u32string> chrome_wrap(std::u32string_view text, float width, float size, std::size_t most)
{
    std::vector<std::u32string> lines;
    std::size_t at = 0;
    bool more = false;
    while (at <= text.size() && !more) {
        std::size_t const feed = std::min(text.find(U'\n', at), text.size());
        std::u32string_view rest = text.substr(at, feed - at);
        do {
            if (lines.size() == most) {
                more = true;
                break;
            }
            // The most of the rest that fits, found by halves.
            std::size_t fits = rest.size();
            if (chrome_text_width(rest, size) > width) {
                std::size_t low = 1;
                std::size_t high = rest.size();
                while (low < high) {
                    std::size_t const middle = (low + high + 1) / 2;
                    if (chrome_text_width(rest.substr(0, middle), size) <= width)
                        low = middle;
                    else
                        high = middle - 1;
                }
                fits = low;
                // Back to the last space, where the line has one.
                if (std::size_t const space = rest.substr(0, fits + 1).rfind(U' '); space != std::u32string_view::npos && space > 0)
                    fits = space;
            }
            lines.emplace_back(rest.substr(0, fits));
            rest.remove_prefix(fits);
            while (!rest.empty() && rest.front() == U' ')
                rest.remove_prefix(1);
        } while (!rest.empty());
        at = feed + 1;
    }
    if (more && !lines.empty())
        lines.back() = chrome_ellipsize(lines.back() + U" …", width, size);
    return lines;
}

}
