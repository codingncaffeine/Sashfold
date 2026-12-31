#include "svg/Svg.h"

#include "svg/Smil.h"

#include "core/Bmp.h"
#include "core/Gif.h"
#include "core/Jpeg.h"
#include "core/Png.h"
#include "css/LengthMath.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "net/DataUrl.h"
#include "net/Url.h"
#include "paint/Blur.h"
#include "paint/Canvas2D.h"
#include "paint/FilterGraph.h"
#include "svg/GlyphPath.h"
#include "text/FontManager.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace sashfold::svg {

namespace {

// --- The microsyntaxes ----------------------------------------------------------

bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

// Reads SVG's number grammar: an optional sign, digits with an optional
// fraction, an optional exponent.
struct Scanner {
    std::string_view text;
    std::size_t pos = 0;

    bool at_end() const { return pos >= text.size(); }
    char peek() const { return at_end() ? '\0' : text[pos]; }

    void skip_space()
    {
        while (!at_end() && is_space(text[pos]))
            ++pos;
    }

    // Whitespace with at most one comma inside it.
    void skip_separator()
    {
        skip_space();
        if (!at_end() && text[pos] == ',') {
            ++pos;
            skip_space();
        }
    }

    bool number(float& out)
    {
        double value = 0;
        if (!real(value))
            return false;
        out = static_cast<float>(value);
        return true;
    }

    bool real(double& out)
    {
        std::size_t i = pos;
        if (i < text.size() && (text[i] == '+' || text[i] == '-'))
            ++i;
        std::size_t const digits_start = i;
        while (i < text.size() && is_digit(text[i]))
            ++i;
        std::size_t fraction_digits = 0;
        if (i < text.size() && text[i] == '.') {
            std::size_t j = i + 1;
            while (j < text.size() && is_digit(text[j]))
                ++j;
            fraction_digits = j - i - 1;
            if (i == digits_start && fraction_digits == 0)
                return false;
            i = j;
        } else if (i == digits_start) {
            return false;
        }
        if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
            std::size_t j = i + 1;
            if (j < text.size() && (text[j] == '+' || text[j] == '-'))
                ++j;
            std::size_t const exponent_start = j;
            while (j < text.size() && is_digit(text[j]))
                ++j;
            if (j > exponent_start)
                i = j;
        }
        std::string const piece(text.substr(pos, i - pos));
        char* end = nullptr;
        double const value = std::strtod(piece.c_str(), &end);
        if (!std::isfinite(value))
            return false;
        out = value;
        pos = i;
        return true;
    }

    // An arc flag: a single 0 or 1, which may run straight into the next
    // number ("a1 1 0 00 10" is legal).
    bool flag(bool& out)
    {
        if (at_end() || (text[pos] != '0' && text[pos] != '1'))
            return false;
        out = text[pos] == '1';
        ++pos;
        return true;
    }
};

std::vector<float> parse_numbers(std::string_view text)
{
    std::vector<float> out;
    Scanner scanner { text };
    scanner.skip_space();
    while (!scanner.at_end()) {
        float value;
        if (!scanner.number(value))
            break;
        out.push_back(value);
        scanner.skip_separator();
    }
    return out;
}

}

std::vector<std::pair<double, double>> parse_point_pairs(std::string_view text)
{
    std::vector<std::pair<double, double>> out;
    Scanner scanner { text };
    scanner.skip_space();
    while (!scanner.at_end()) {
        std::pair<double, double> point {};
        if (!scanner.real(point.first))
            return {};
        scanner.skip_separator();
        // A last coordinate alone ends the list where it was.
        if (scanner.at_end())
            break;
        if (!scanner.real(point.second))
            return {};
        out.push_back(point);
        scanner.skip_separator();
    }
    return out;
}

std::vector<Point> parse_points(std::string_view text)
{
    std::vector<Point> out;
    for (auto const& [x, y] : parse_point_pairs(text))
        out.push_back(Point { static_cast<float>(x), static_cast<float>(y) });
    return out;
}

namespace {

// A length in SVG's units to px. `percent_base` is what a percentage is
// of; `em` the font size. A bare number is px (user units).
std::optional<float> parse_length(std::string_view text, float percent_base, float em)
{
    Scanner scanner { text };
    scanner.skip_space();
    float value;
    if (!scanner.number(value))
        return std::nullopt;
    std::string_view unit = text.substr(scanner.pos);
    while (!unit.empty() && is_space(unit.back()))
        unit.remove_suffix(1);
    if (unit.empty() || unit == "px")
        return value;
    if (unit == "%")
        return value / 100 * percent_base;
    if (unit == "em")
        return value * em;
    if (unit == "ex")
        return value * em / 2;
    if (unit == "pt")
        return value * 96 / 72;
    if (unit == "pc")
        return value * 16;
    if (unit == "in")
        return value * 96;
    if (unit == "cm")
        return value * 96 / 2.54f;
    if (unit == "mm")
        return value * 96 / 25.4f;
    if (unit == "rem")
        return value * 16;
    return std::nullopt;
}

bool ascii_ci_equals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        char x = a[i];
        char y = b[i];
        if (x >= 'A' && x <= 'Z')
            x = static_cast<char>(x + 32);
        if (y >= 'A' && y <= 'Z')
            y = static_cast<char>(y + 32);
        if (x != y)
            return false;
    }
    return true;
}

std::string_view trimmed(std::string_view text)
{
    while (!text.empty() && is_space(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && is_space(text.back()))
        text.remove_suffix(1);
    return text;
}

// The id a url(#id) or a bare #id names; empty when it is neither.
std::string reference_of(std::string_view text)
{
    text = trimmed(text);
    if (text.starts_with("url(")) {
        text.remove_prefix(4);
        std::size_t const close = text.find(')');
        if (close == std::string_view::npos)
            return {};
        text = trimmed(text.substr(0, close));
        if (text.size() >= 2 && (text.front() == '"' || text.front() == '\''))
            text = text.substr(1, text.size() - 2);
    }
    if (!text.starts_with('#'))
        return {};
    return std::string(text.substr(1));
}

} // namespace

Matrix parse_transform(std::string_view text)
{
    Matrix result;
    Scanner scanner { text };
    scanner.skip_space();
    while (!scanner.at_end()) {
        std::size_t const start = scanner.pos;
        while (!scanner.at_end() && ((scanner.peek() >= 'a' && scanner.peek() <= 'z') || (scanner.peek() >= 'A' && scanner.peek() <= 'Z')))
            ++scanner.pos;
        std::string_view const name = text.substr(start, scanner.pos - start);
        scanner.skip_space();
        if (scanner.peek() != '(')
            break;
        ++scanner.pos;
        std::vector<float> args;
        scanner.skip_space();
        while (!scanner.at_end() && scanner.peek() != ')') {
            float value;
            if (!scanner.number(value))
                return result; // a malformed list applies nothing after it
            args.push_back(value);
            scanner.skip_separator();
        }
        if (scanner.peek() != ')')
            break;
        ++scanner.pos;
        Matrix step;
        if (name == "matrix" && args.size() == 6) {
            step = Matrix { args[0], args[1], args[2], args[3], args[4], args[5] };
        } else if (name == "translate" && (args.size() == 1 || args.size() == 2)) {
            step = Matrix::translate(args[0], args.size() == 2 ? args[1] : 0);
        } else if (name == "scale" && (args.size() == 1 || args.size() == 2)) {
            step = Matrix::scale(args[0], args.size() == 2 ? args[1] : args[0]);
        } else if (name == "rotate" && (args.size() == 1 || args.size() == 3)) {
            step = Matrix::rotate(args[0]);
            if (args.size() == 3)
                step = Matrix::translate(-args[1], -args[2]).then(step).then(Matrix::translate(args[1], args[2]));
        } else if (name == "skewX" && args.size() == 1) {
            step = Matrix::skew_x(args[0]);
        } else if (name == "skewY" && args.size() == 1) {
            step = Matrix::skew_y(args[0]);
        } else {
            return result;
        }
        // Later items in the list apply first to a point: the list is a
        // product written left to right.
        result = step.then(result);
        scanner.skip_separator();
    }
    return result;
}

bool path_data_valid(std::string_view data)
{
    std::size_t at = 0;
    auto const space = [&] {
        while (at < data.size() && (data[at] == ' ' || data[at] == '\t' || data[at] == '\n' || data[at] == '\r' || data[at] == '\f' || data[at] == ','))
            ++at;
    };
    auto const number = [&] {
        space();
        std::size_t const from = at;
        if (at < data.size() && (data[at] == '+' || data[at] == '-'))
            ++at;
        bool digits = false;
        while (at < data.size() && data[at] >= '0' && data[at] <= '9') {
            ++at;
            digits = true;
        }
        if (at < data.size() && data[at] == '.') {
            ++at;
            while (at < data.size() && data[at] >= '0' && data[at] <= '9') {
                ++at;
                digits = true;
            }
        }
        if (digits && at < data.size() && (data[at] == 'e' || data[at] == 'E')) {
            std::size_t const mark = at++;
            if (at < data.size() && (data[at] == '+' || data[at] == '-'))
                ++at;
            if (at >= data.size() || data[at] < '0' || data[at] > '9')
                at = mark;
            while (at < data.size() && data[at] >= '0' && data[at] <= '9')
                ++at;
        }
        if (!digits)
            at = from;
        return digits;
    };
    constexpr std::string_view commands = "MmLlHhVvCcSsQqTtAaZz";
    constexpr int counts[] = { 2, 2, 2, 2, 1, 1, 1, 1, 6, 6, 4, 4, 4, 4, 2, 2, 7, 7, 0, 0 };
    space();
    if (at >= data.size() || (data[at] != 'M' && data[at] != 'm'))
        return false;
    while (true) {
        space();
        if (at >= data.size())
            return true;
        std::size_t const which = commands.find(data[at]);
        if (which == std::string_view::npos)
            return false;
        ++at;
        int const count = counts[which];
        if (count == 0)
            continue;
        // At least one set, then as many more as follow.
        for (bool first = true;; first = false) {
            space();
            if (!first && (at >= data.size() || commands.find(data[at]) != std::string_view::npos))
                break;
            for (int i = 0; i < count; ++i) {
                if (!number())
                    return false;
            }
        }
    }
}

int path_command_arity(char command)
{
    switch (command) {
    case 'M': case 'm': case 'L': case 'l': case 'T': case 't': return 2;
    case 'H': case 'h': case 'V': case 'v': return 1;
    case 'C': case 'c': return 6;
    case 'S': case 's': case 'Q': case 'q': return 4;
    case 'A': case 'a': return 7;
    case 'Z': case 'z': return 0;
    default: return -1;
    }
}

std::vector<PathSegment> path_segments(std::string_view data, bool* whole)
{
    std::vector<PathSegment> segments;
    if (whole)
        *whole = false;
    Scanner scanner { data };
    scanner.skip_space();
    char command = '\0';
    bool first = true;
    while (true) {
        scanner.skip_space();
        if (scanner.at_end()) {
            if (whole)
                *whole = true;
            return segments;
        }
        char const c = scanner.peek();
        bool repeated = false;
        if (path_command_arity(c) >= 0) {
            command = c;
            ++scanner.pos;
        } else if (command == '\0' || command == 'Z' || command == 'z') {
            return segments; // numbers with no command to take them
        } else {
            // Another set of numbers for the command before: after a
            // moveto they are linetos.
            repeated = true;
            if (command == 'M')
                command = 'L';
            else if (command == 'm')
                command = 'l';
        }
        if (first && command != 'M' && command != 'm')
            return {}; // path data begins with a moveto
        first = false;
        PathSegment segment;
        segment.command = command;
        int const arity = path_command_arity(command);
        Scanner const before = scanner;
        bool read = true;
        for (int i = 0; i < arity && read; ++i) {
            // A comma may stand between numbers, never before the first.
            if (i > 0 || repeated)
                scanner.skip_separator();
            else
                scanner.skip_space();
            if ((command == 'A' || command == 'a') && (i == 3 || i == 4)) {
                bool flag = false;
                read = scanner.flag(flag);
                segment.values[static_cast<std::size_t>(i)] = flag ? 1.0f : 0.0f;
            } else {
                read = scanner.number(segment.values[static_cast<std::size_t>(i)]);
            }
        }
        if (!read) {
            // White space, or a comma, after the last whole segment is no
            // error; anything else is.
            Scanner rest = before;
            rest.skip_space();
            if (rest.at_end() && repeated && whole)
                *whole = true;
            return segments;
        }
        segments.push_back(segment);
    }
}

namespace {

// A number as CSS says it back: the shortest text that reads back as the
// same float, with no exponent for the sizes path data holds.
std::string number_text(float value)
{
    if (value == 0)
        return "0";
    char buffer[64];
    int const written = std::snprintf(buffer, sizeof buffer, "%.6g", static_cast<double>(value));
    std::string text(buffer, static_cast<std::size_t>(written > 0 ? written : 0));
    if (text.find('e') != std::string::npos) {
        std::snprintf(buffer, sizeof buffer, "%.6f", static_cast<double>(value));
        text = buffer;
        while (text.find('.') != std::string::npos && (text.back() == '0' || text.back() == '.')) {
            bool const dot = text.back() == '.';
            text.pop_back();
            if (dot)
                break;
        }
    }
    return text;
}

}

std::string path_segments_text(std::span<PathSegment const> segments)
{
    std::string text;
    for (PathSegment const& segment : segments) {
        if (!text.empty())
            text += ' ';
        text += segment.command;
        int const arity = path_command_arity(segment.command);
        for (int i = 0; i < arity; ++i) {
            text += ' ';
            text += number_text(segment.values[static_cast<std::size_t>(i)]);
        }
    }
    return text;
}

std::optional<std::string> canonical_path_data(std::string_view data)
{
    bool whole = false;
    std::vector<PathSegment> const segments = path_segments(data, &whole);
    if (!whole)
        return std::nullopt;
    return path_segments_text(segments);
}

Path parse_path_data(std::string_view data)
{
    Path path;
    Scanner scanner { data };
    scanner.skip_space();
    char command = '\0';
    Point pen;
    Point start;
    // The last control point, for the smooth curve commands' reflection.
    std::optional<Point> last_cubic_control;
    std::optional<Point> last_quadratic_control;
    auto const number = [&](float& out) {
        scanner.skip_separator();
        return scanner.number(out);
    };
    auto const point = [&](Point& out, bool relative) {
        float x;
        float y;
        if (!number(x) || !number(y))
            return false;
        out = relative ? Point { pen.x + x, pen.y + y } : Point { x, y };
        return true;
    };
    while (!scanner.at_end()) {
        scanner.skip_space();
        if (scanner.at_end())
            break;
        char const c = scanner.peek();
        bool const letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (letter) {
            command = c;
            ++scanner.pos;
        } else if (command == '\0') {
            break; // numbers before any command
        } else if (command == 'M') {
            command = 'L'; // repeated moveto coordinates are linetos
        } else if (command == 'm') {
            command = 'l';
        } else if (command == 'Z' || command == 'z') {
            break; // nothing may follow a closepath but a command
        }
        bool const relative = command >= 'a' && command <= 'z';
        char const upper = relative ? static_cast<char>(command - 32) : command;
        std::optional<Point> cubic_control;
        std::optional<Point> quadratic_control;
        switch (upper) {
        case 'M': {
            Point p;
            if (!point(p, relative))
                return path;
            path.move_to(p);
            pen = start = p;
            break;
        }
        case 'L': {
            Point p;
            if (!point(p, relative))
                return path;
            path.line_to(p);
            pen = p;
            break;
        }
        case 'H': {
            float x;
            if (!number(x))
                return path;
            pen = Point { relative ? pen.x + x : x, pen.y };
            path.line_to(pen);
            break;
        }
        case 'V': {
            float y;
            if (!number(y))
                return path;
            pen = Point { pen.x, relative ? pen.y + y : y };
            path.line_to(pen);
            break;
        }
        case 'C': {
            Point c1;
            Point c2;
            Point p;
            if (!point(c1, relative) || !point(c2, relative) || !point(p, relative))
                return path;
            path.cubic_to(c1, c2, p);
            cubic_control = c2;
            pen = p;
            break;
        }
        case 'S': {
            Point c2;
            Point p;
            if (!point(c2, relative) || !point(p, relative))
                return path;
            Point const c1 = last_cubic_control
                ? Point { 2 * pen.x - last_cubic_control->x, 2 * pen.y - last_cubic_control->y }
                : pen;
            path.cubic_to(c1, c2, p);
            cubic_control = c2;
            pen = p;
            break;
        }
        case 'Q': {
            Point control;
            Point p;
            if (!point(control, relative) || !point(p, relative))
                return path;
            path.quadratic_to(control, p);
            quadratic_control = control;
            pen = p;
            break;
        }
        case 'T': {
            Point p;
            if (!point(p, relative))
                return path;
            Point const control = last_quadratic_control
                ? Point { 2 * pen.x - last_quadratic_control->x, 2 * pen.y - last_quadratic_control->y }
                : pen;
            path.quadratic_to(control, p);
            quadratic_control = control;
            pen = p;
            break;
        }
        case 'A': {
            float rx;
            float ry;
            float rotation;
            bool large;
            bool sweep;
            if (!number(rx) || !number(ry) || !number(rotation))
                return path;
            scanner.skip_separator();
            if (!scanner.flag(large))
                return path;
            scanner.skip_separator();
            if (!scanner.flag(sweep))
                return path;
            Point p;
            if (!point(p, relative))
                return path;
            path.arc_to(rx, ry, rotation, large, sweep, p);
            pen = p;
            break;
        }
        case 'Z':
            path.close();
            pen = start;
            break;
        default:
            return path;
        }
        last_cubic_control = cubic_control;
        last_quadratic_control = quadratic_control;
        if (path.segments.size() > 200000)
            return path; // enough of anything
    }
    return path;
}

namespace {

// --- The document ---------------------------------------------------------------

std::string_view attribute(dom::Element const& element, std::string_view name)
{
    // What a SMIL animation makes of the attribute at this moment, when
    // one animates it.
    if (element.document().smil) {
        if (std::optional<std::string_view> const animated = SmilTimeline::find(element.document())->animated_attribute(element, name))
            return *animated;
    }
    dom::Attr const* const found = element.find_attribute(name);
    return found ? std::string_view(found->value) : std::string_view();
}

// href, or the older xlink:href.
std::string_view href_of(dom::Element const& element)
{
    for (dom::Attr const& attr : element.attributes()) {
        if (attr.local_name == "href")
            return attr.value;
    }
    return {};
}

struct ViewBox {
    float x = 0;
    float y = 0;
    float width = 0;
    float height = 0;
};

std::optional<ViewBox> parse_view_box(std::string_view text)
{
    std::vector<float> const numbers = parse_numbers(text);
    if (numbers.size() != 4 || !(numbers[2] > 0) || !(numbers[3] > 0))
        return std::nullopt;
    return ViewBox { numbers[0], numbers[1], numbers[2], numbers[3] };
}

// A viewBox with a zero width or height disables the element's rendering
// (SVG 2 §8.8); as a picture, it is one with nothing in it.
bool view_box_disables(std::string_view text)
{
    std::vector<float> const numbers = parse_numbers(text);
    return numbers.size() == 4 && (numbers[2] <= 0 || numbers[3] <= 0);
}

// preserveAspectRatio: the alignment and whether the viewBox is fitted
// inside (meet) or made to cover (slice) the viewport, or stretched.
struct AspectRatio {
    bool none = false;
    float align_x = 0.5f; // 0 = min, 0.5 = mid, 1 = max
    float align_y = 0.5f;
    bool slice = false;
};

AspectRatio parse_aspect_ratio(std::string_view text)
{
    AspectRatio ratio;
    Scanner scanner { text };
    scanner.skip_space();
    std::size_t const start = scanner.pos;
    while (!scanner.at_end() && !is_space(scanner.peek()))
        ++scanner.pos;
    std::string_view const align = text.substr(start, scanner.pos - start);
    if (align == "none") {
        ratio.none = true;
    } else if (align.size() == 8 && align.starts_with('x')) {
        auto const part = [](std::string_view word) -> std::optional<float> {
            if (word == "Min")
                return 0.0f;
            if (word == "Mid")
                return 0.5f;
            if (word == "Max")
                return 1.0f;
            return std::nullopt;
        };
        std::optional<float> const x = part(align.substr(1, 3));
        std::optional<float> const y = align[4] == 'Y' ? part(align.substr(5, 3)) : std::nullopt;
        if (x && y) {
            ratio.align_x = *x;
            ratio.align_y = *y;
        }
    }
    scanner.skip_space();
    if (text.substr(scanner.pos).starts_with("slice"))
        ratio.slice = true;
    return ratio;
}

// The transform that puts a viewBox into a viewport (§8.8).
Matrix view_box_transform(std::optional<ViewBox> const& box, AspectRatio const& ratio, float x, float y,
    float width, float height)
{
    if (!box || width <= 0 || height <= 0)
        return Matrix::translate(x, y);
    float sx = width / box->width;
    float sy = height / box->height;
    if (!ratio.none) {
        float const s = ratio.slice ? std::max(sx, sy) : std::min(sx, sy);
        sx = sy = s;
    }
    float const tx = x - box->x * sx + (width - box->width * sx) * ratio.align_x;
    float const ty = y - box->y * sy + (height - box->height * sy) * ratio.align_y;
    return Matrix { sx, 0, 0, sy, tx, ty };
}

struct Context {
    dom::Element const& root;
    css::StyleMap const& styles;
    Bitmap& target;
    std::unordered_map<std::string, dom::Element const*> ids;
    // A budget on the work one document may ask for, so a hostile file
    // cannot spin the renderer: every shape and every text run spends one.
    int budget = 200000;
    // The pictures the page has fetched for <image> elements; null has none.
    Pictures const* pictures = nullptr;
    // Pixels still to be spent on drawing groups apart from the picture, to
    // be faded, filtered or masked as one.
    std::int64_t group_pixels = std::int64_t { 1 } << 29;
    // The masks being drawn, so that one that reaches itself is stopped.
    std::vector<dom::Element const*> masks;
};

struct State {
    Matrix ctm;
    float opacity = 1;
    // The viewport a percentage is of, in user units.
    float viewport_width = 0;
    float viewport_height = 0;
    std::shared_ptr<Mask const> clip; // null: none
    int depth = 0;
};

css::ComputedStyle const* style_of(Context const& context, dom::Element const& element)
{
    auto const it = context.styles.find(&element);
    return it == context.styles.end() ? nullptr : &it->second;
}

Box local_bbox(dom::Element const& element, float viewport_width, float viewport_height, StyleOf const& style_of, int depth);

// An element's own transform (SVG 2 §8.5, css-transforms-1 §6.1 and
// css-transforms-2 §7): the transform property where a style gives one,
// else what the attribute says; before it translate, rotate and scale; all
// of it about transform-origin, measured in the reference box that
// transform-box names — the viewport, or the element's own bounding box.
// An element with no origin written turns about its user space's origin.
// What reaches out of the page's plane is seen flat.
Matrix element_transform(dom::Element const& element, css::ComputedStyle const* style, float viewport_width, float viewport_height,
    StyleOf const& style_of)
{
    Matrix const written = parse_transform(attribute(element, "transform"));
    if (!style || !style->transforms)
        return written;
    css::Transforms const& t = *style->transforms;
    if (!t.any() && !t.origin_set)
        return written;
    double left = 0;
    double top = 0;
    auto width = static_cast<double>(viewport_width);
    auto height = static_cast<double>(viewport_height);
    if (t.box != css::TransformBox::ViewBox) {
        Box box = local_bbox(element, viewport_width, viewport_height, style_of, 0);
        bool const with_stroke = t.box == css::TransformBox::StrokeBox || t.box == css::TransformBox::BorderBox;
        if (with_stroke && style->stroke.kind != css::SvgPaint::Kind::None) {
            // A percentage is of the viewport's diagonal over the square root of two.
            float const diagonal = std::sqrt((viewport_width * viewport_width + viewport_height * viewport_height) / 2);
            float const half = (style->stroke_width.kind == css::LengthPercent::Kind::Percent
                                       ? style->stroke_width.value / 100 * diagonal
                                       : style->stroke_width.value)
                / 2;
            box = Box { box.left - half, box.top - half, box.right + half, box.bottom + half };
        }
        left = static_cast<double>(box.left);
        top = static_cast<double>(box.top);
        width = static_cast<double>(box.right - box.left);
        height = static_cast<double>(box.bottom - box.top);
    }
    double const origin_x = left + (t.origin_set ? t.origin_x.resolve(width) : 0);
    double const origin_y = top + (t.origin_set ? t.origin_y.resolve(height) : 0);
    css::Matrix4 matrix = css::Matrix4::translation(origin_x, origin_y);
    if (t.translate)
        matrix = matrix * css::Matrix4::translation(t.translate->x.resolve(width), t.translate->y.resolve(height));
    if (t.rotate)
        matrix = matrix * css::Matrix4::rotation(t.rotate->x, t.rotate->y, t.rotate->z, t.rotate->degrees);
    if (t.scale)
        matrix = matrix * css::Matrix4::scaling(t.scale->x, t.scale->y, t.scale->z);
    matrix = matrix * (t.list ? t.list->matrix(width, height)
                              : css::Matrix4::affine(static_cast<double>(written.a), static_cast<double>(written.b),
                                    static_cast<double>(written.c), static_cast<double>(written.d), static_cast<double>(written.e),
                                    static_cast<double>(written.f)));
    matrix = matrix * css::Matrix4::translation(-origin_x, -origin_y);
    return Matrix { static_cast<float>(matrix.m[0][0]), static_cast<float>(matrix.m[0][1]), static_cast<float>(matrix.m[1][0]),
        static_cast<float>(matrix.m[1][1]), static_cast<float>(matrix.m[3][0]), static_cast<float>(matrix.m[3][1]) };
}

// The same, for the renderer: the styles are the context's.
Matrix element_transform(Context const& context, State const& state, dom::Element const& element, css::ComputedStyle const* style)
{
    if (!style || !style->transforms)
        return parse_transform(attribute(element, "transform"));
    StyleOf const styles = [&context](dom::Element const& of) { return style_of(context, of); };
    return element_transform(element, style, state.viewport_width, state.viewport_height, styles);
}

void collect_ids(Context& context, dom::Node const& node)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        std::string_view const id = attribute(element, "id");
        if (!id.empty())
            context.ids.emplace(std::string(id), &element);
    }
    for (dom::Node const* child : node.children())
        collect_ids(context, *child);
}

// The first element of each id in a whole document, kept for as long as
// the document stays as it is: what a reference out of the <svg> being
// drawn is looked up in.
std::unordered_map<std::string, dom::Element const*> const& document_ids(dom::Document const& document)
{
    struct Kept {
        dom::Document const* document = nullptr;
        std::uint64_t tree = 0;
        std::uint64_t attributes = 0;
        std::unordered_map<std::string, dom::Element const*> ids;
    };
    thread_local Kept kept;
    if (kept.document != &document || kept.tree != document.tree_version() || kept.attributes != document.attribute_version()
        || kept.ids.empty()) {
        kept.document = &document;
        kept.tree = document.tree_version();
        kept.attributes = document.attribute_version();
        kept.ids.clear();
        std::vector<dom::Node const*> pending { &document };
        while (!pending.empty()) {
            dom::Node const* const node = pending.back();
            pending.pop_back();
            if (node->is_element()) {
                auto const& element = static_cast<dom::Element const&>(*node);
                if (dom::Attr const* const id = element.find_attribute("id"); id && !id->value.empty())
                    kept.ids.try_emplace(id->value, &element);
            }
            std::vector<dom::Node*> const& children = node->children();
            for (auto child = children.rbegin(); child != children.rend(); ++child)
                pending.push_back(*child);
        }
    }
    return kept.ids;
}

// An element a reference names: one inside the <svg> being drawn, else
// one anywhere in its document (a <use> of a symbol kept in another,
// hidden <svg>, as pages keep their icons).
dom::Element const* element_by_id(Context const& context, std::string const& id)
{
    auto const it = context.ids.find(id);
    if (it != context.ids.end())
        return it->second;
    auto const& all = document_ids(context.root.document());
    auto const found = all.find(id);
    return found == all.end() ? nullptr : found->second;
}

float diagonal_base(State const& state)
{
    // A percentage length that is neither horizontal nor vertical — a
    // radius, a stroke width — is of the viewport's normalized diagonal.
    return std::sqrt((state.viewport_width * state.viewport_width + state.viewport_height * state.viewport_height) / 2);
}

// What a computed length comes to against the size its percentage is of.
float resolved(css::LengthPercent const& length, float percent_base)
{
    switch (length.kind) {
    case css::LengthPercent::Kind::Px: return length.value;
    case css::LengthPercent::Kind::Percent: return length.value / 100 * percent_base;
    case css::LengthPercent::Kind::Calc: return length.value + length.percent / 100 * percent_base;
    case css::LengthPercent::Kind::Math: return css::resolve_expression(length.expression, percent_base);
    default: return 0;
    }
}

// The geometry property an attribute of this element is (SVG 2 §7.1), in
// the element's style: a circle's cx, a rectangle's width. Null when the
// attribute is no property on this element (a <use>'s x, a line's x1).
css::LengthPercent const* geometry_property(dom::Element const& element, std::string_view name, css::ComputedStyle const& style)
{
    std::string const& tag = element.local_name();
    css::SvgGeometry const& geometry = style.svg_geometry();
    // A nested <svg> is placed and sized by its attributes alone: the
    // width and height properties do not apply to it (svgwg #1059), as
    // Chrome and Firefox both have it.
    bool const box = tag == "rect" || tag == "image" || tag == "foreignObject";
    if (name == "cx" && (tag == "circle" || tag == "ellipse"))
        return &geometry.cx;
    if (name == "cy" && (tag == "circle" || tag == "ellipse"))
        return &geometry.cy;
    if (name == "r" && tag == "circle")
        return &geometry.r;
    if (name == "rx" && (tag == "ellipse" || tag == "rect"))
        return &geometry.rx;
    if (name == "ry" && (tag == "ellipse" || tag == "rect"))
        return &geometry.ry;
    if (name == "x" && box)
        return &geometry.x;
    if (name == "y" && box)
        return &geometry.y;
    if (name == "width" && box)
        return &style.width;
    if (name == "height" && box)
        return &style.height;
    return nullptr;
}

// A length an element's geometry is given by: its geometry property where
// the element has a style and the attribute is one (the attribute is in
// the style then, as a presentation attribute, under whatever a stylesheet
// says), else what the attribute says. `fallback` for none, and for `auto`.
float length_attribute(dom::Element const& element, std::string_view name, float percent_base, float em,
    float fallback = 0, css::ComputedStyle const* style = nullptr)
{
    if (style != nullptr) {
        if (css::LengthPercent const* const property = geometry_property(element, name, *style))
            return property->is_auto() ? fallback : resolved(*property, percent_base);
    }
    std::string_view const text = attribute(element, name);
    if (text.empty())
        return fallback;
    return parse_length(text, percent_base, em).value_or(fallback);
}

float em_of(css::ComputedStyle const* style)
{
    return style ? style->font_size : 16.0f;
}

// --- Paint ----------------------------------------------------------------------

struct GradientStop {
    float offset;
    Color color;
};

struct Gradient {
    bool radial = false;
    Point p1; // linear: from
    Point p2; // linear: to
    Point centre; // radial
    Point focus;
    float radius = 0;
    Matrix to_gradient; // device px -> gradient space
    enum class Spread : std::uint8_t { Pad, Reflect, Repeat } spread = Spread::Pad;
    std::vector<GradientStop> stops;
};

struct ResolvedPaint {
    bool none = true;
    Color color;
    std::shared_ptr<Gradient const> gradient;
};

Color mix(Color a, Color b, float t)
{
    auto const channel = [&](std::uint8_t x, std::uint8_t y) {
        return static_cast<std::uint8_t>(std::clamp(std::lround(x + (y - x) * t), 0L, 255L));
    };
    return Color { channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), channel(a.a, b.a) };
}

Color gradient_color_at(Gradient const& gradient, float x, float y)
{
    if (gradient.stops.empty())
        return Color::rgba(0, 0, 0, 0);
    Point const p = gradient.to_gradient.apply(Point { x, y });
    float t;
    if (!gradient.radial) {
        float const dx = gradient.p2.x - gradient.p1.x;
        float const dy = gradient.p2.y - gradient.p1.y;
        float const len2 = dx * dx + dy * dy;
        t = len2 > 0 ? ((p.x - gradient.p1.x) * dx + (p.y - gradient.p1.y) * dy) / len2 : 0;
    } else {
        // Where the ray from the focus through the point meets the circle:
        // the fraction of the way there the point is (§14.2.3).
        float const fx = gradient.focus.x;
        float const fy = gradient.focus.y;
        float const cx = gradient.centre.x;
        float const cy = gradient.centre.y;
        float const r = gradient.radius;
        if (r <= 0) {
            t = 1;
        } else {
            float const dx = p.x - fx;
            float const dy = p.y - fy;
            float const ex = fx - cx;
            float const ey = fy - cy;
            float const a = dx * dx + dy * dy;
            if (a <= 1e-12f) {
                t = 0;
            } else {
                float const b = 2 * (dx * ex + dy * ey);
                float const c = ex * ex + ey * ey - r * r;
                float const disc = b * b - 4 * a * c;
                float const s = disc > 0 ? (-b + std::sqrt(disc)) / (2 * a) : 0;
                t = s > 0 ? 1 / s : 1;
            }
        }
    }
    if (!std::isfinite(t))
        t = 0; // a degenerate geometry: the first stop's colour
    switch (gradient.spread) {
    case Gradient::Spread::Pad:
        t = std::clamp(t, 0.0f, 1.0f);
        break;
    case Gradient::Spread::Repeat:
        t = t - std::floor(t);
        break;
    case Gradient::Spread::Reflect: {
        float const m = std::fmod(std::abs(t), 2.0f);
        t = m > 1 ? 2 - m : m;
        break;
    }
    }
    if (t <= gradient.stops.front().offset)
        return gradient.stops.front().color;
    for (std::size_t i = 1; i < gradient.stops.size(); ++i) {
        GradientStop const& a = gradient.stops[i - 1];
        GradientStop const& b = gradient.stops[i];
        if (t <= b.offset) {
            float const span = b.offset - a.offset;
            return span > 0 ? mix(a.color, b.color, (t - a.offset) / span) : b.color;
        }
    }
    return gradient.stops.back().color;
}

bool is_gradient(dom::Element const& element)
{
    return element.is_svg("linearGradient") || element.is_svg("radialGradient");
}

// A gradient element's attribute, following its href chain when it
// leaves one out (§14.2.2).
std::string_view gradient_attribute(Context const& context, dom::Element const& element, std::string_view name)
{
    dom::Element const* current = &element;
    for (int hops = 0; current && hops < 8; ++hops) {
        std::string_view const value = attribute(*current, name);
        if (!value.empty())
            return value;
        std::string const id = reference_of(href_of(*current));
        current = id.empty() ? nullptr : element_by_id(context, id);
        if (current && !is_gradient(*current))
            break;
    }
    return {};
}

// The stops: the element's own, else the first in its chain that has any.
void gradient_stops(Context const& context, dom::Element const& element, std::vector<GradientStop>& out)
{
    dom::Element const* current = &element;
    for (int hops = 0; current && hops < 8; ++hops) {
        for (dom::Node const* child : current->children()) {
            if (!child->is_element())
                continue;
            auto const& stop = static_cast<dom::Element const&>(*child);
            if (!stop.is_svg("stop"))
                continue;
            css::ComputedStyle const* style = style_of(context, stop);
            std::string_view const text = attribute(stop, "offset");
            float offset = 0;
            if (!text.empty()) {
                Scanner scanner { text };
                scanner.skip_space();
                if (scanner.number(offset) && text.substr(scanner.pos).starts_with('%'))
                    offset /= 100;
            }
            offset = std::clamp(offset, 0.0f, 1.0f);
            // Offsets never go backwards: each is at least the one before.
            if (!out.empty())
                offset = std::max(offset, out.back().offset);
            Color color = style ? style->stop_color : Color::rgb(0, 0, 0);
            float const opacity = style ? style->stop_opacity : 1.0f;
            color.a = static_cast<std::uint8_t>(std::lround(color.a * std::clamp(opacity, 0.0f, 1.0f)));
            out.push_back(GradientStop { offset, color });
        }
        if (!out.empty())
            return;
        std::string const id = reference_of(href_of(*current));
        current = id.empty() ? nullptr : element_by_id(context, id);
        if (current && !is_gradient(*current))
            break;
    }
}

// Builds the gradient a shape is painted with: its geometry in the
// shape's bounding box (the default) or in user space, with its own
// transform, mapped back from device pixels.
std::shared_ptr<Gradient const> build_gradient(Context const& context, State const& state,
    dom::Element const& element, css::ComputedStyle const* style, std::optional<Box> const& bbox)
{
    auto gradient = std::make_shared<Gradient>();
    gradient->radial = element.is_svg("radialGradient");
    bool const in_bbox = !ascii_ci_equals(trimmed(gradient_attribute(context, element, "gradientUnits")), "userSpaceOnUse");
    if (in_bbox && (!bbox || bbox->right - bbox->left <= 0 || bbox->bottom - bbox->top <= 0))
        return nullptr; // nothing to be a fraction of
    float const em = em_of(style);
    auto const coordinate = [&](std::string_view name, float fallback_fraction, bool horizontal) {
        std::string_view const text = gradient_attribute(context, element, name);
        if (in_bbox) {
            if (text.empty())
                return fallback_fraction;
            Scanner scanner { text };
            scanner.skip_space();
            float value;
            if (!scanner.number(value))
                return fallback_fraction;
            return text.substr(scanner.pos).starts_with('%') ? value / 100 : value;
        }
        float const base = horizontal ? state.viewport_width : state.viewport_height;
        if (text.empty())
            return fallback_fraction * base;
        return parse_length(text, base, em).value_or(fallback_fraction * base);
    };
    if (!gradient->radial) {
        gradient->p1 = Point { coordinate("x1", 0, true), coordinate("y1", 0, false) };
        gradient->p2 = Point { coordinate("x2", 1, true), coordinate("y2", 0, false) };
    } else {
        gradient->centre = Point { coordinate("cx", 0.5f, true), coordinate("cy", 0.5f, false) };
        std::string_view const r = gradient_attribute(context, element, "r");
        if (in_bbox) {
            float value = 0.5f;
            if (!r.empty()) {
                Scanner scanner { r };
                scanner.skip_space();
                if (scanner.number(value) && r.substr(scanner.pos).starts_with('%'))
                    value /= 100;
            }
            gradient->radius = value;
        } else {
            gradient->radius = r.empty() ? 0.5f * diagonal_base(state) : parse_length(r, diagonal_base(state), em).value_or(0);
        }
        std::string_view const fx = gradient_attribute(context, element, "fx");
        std::string_view const fy = gradient_attribute(context, element, "fy");
        gradient->focus = Point { fx.empty() ? gradient->centre.x : coordinate("fx", 0.5f, true),
            fy.empty() ? gradient->centre.y : coordinate("fy", 0.5f, false) };
        // A focus outside the circle is moved onto its edge.
        float const dx = gradient->focus.x - gradient->centre.x;
        float const dy = gradient->focus.y - gradient->centre.y;
        float const dist = std::sqrt(dx * dx + dy * dy);
        if (dist > gradient->radius * 0.999f && dist > 0) {
            float const s = gradient->radius * 0.999f / dist;
            gradient->focus = Point { gradient->centre.x + dx * s, gradient->centre.y + dy * s };
        }
    }
    std::string_view const spread = trimmed(gradient_attribute(context, element, "spreadMethod"));
    if (spread == "reflect")
        gradient->spread = Gradient::Spread::Reflect;
    else if (spread == "repeat")
        gradient->spread = Gradient::Spread::Repeat;
    gradient_stops(context, element, gradient->stops);
    if (gradient->stops.empty())
        return nullptr;
    // Gradient space to user space, then to the device.
    Matrix to_user = parse_transform(gradient_attribute(context, element, "gradientTransform"));
    if (in_bbox)
        to_user = to_user.then(Matrix::scale(bbox->right - bbox->left, bbox->bottom - bbox->top))
                      .then(Matrix::translate(bbox->left, bbox->top));
    std::optional<Matrix> const inverse = to_user.then(state.ctm).inverse();
    if (!inverse)
        return nullptr;
    gradient->to_gradient = *inverse;
    return gradient;
}

ResolvedPaint resolve_paint(Context const& context, State const& state, css::SvgPaint const& paint,
    css::ComputedStyle const* style, std::optional<Box> const& bbox)
{
    ResolvedPaint out;
    switch (paint.kind) {
    case css::SvgPaint::Kind::None:
        return out;
    case css::SvgPaint::Kind::Color:
        out.none = false;
        out.color = paint.color;
        return out;
    case css::SvgPaint::Kind::CurrentColor:
        out.none = false;
        out.color = style ? style->color : Color::rgb(0, 0, 0);
        return out;
    case css::SvgPaint::Kind::Reference: {
        dom::Element const* const server = element_by_id(context, paint.reference);
        if (server && is_gradient(*server)) {
            std::shared_ptr<Gradient const> gradient = build_gradient(context, state, *server, style, bbox);
            if (gradient) {
                out.none = false;
                out.gradient = std::move(gradient);
                return out;
            }
            // A gradient with no stops paints nothing (§14.2.2).
            if (server->children().empty() && !paint.has_fallback)
                return out;
        }
        if (paint.has_fallback) {
            out.none = false;
            out.color = paint.color;
        }
        return out;
    }
    }
    return out;
}

// --- Drawing --------------------------------------------------------------------

void paint_mask(Context& context, State const& state, Mask const& mask, ResolvedPaint const& paint, float alpha)
{
    if (mask.empty() || paint.none || alpha <= 0)
        return;
    Bitmap& target = context.target;
    for (int row = 0; row < mask.height; ++row) {
        int const y = mask.top + row;
        if (y < 0 || y >= target.height())
            continue;
        for (int column = 0; column < mask.width; ++column) {
            int const x = mask.left + column;
            if (x < 0 || x >= target.width())
                continue;
            unsigned coverage = mask.alpha[static_cast<std::size_t>(row) * static_cast<std::size_t>(mask.width)
                + static_cast<std::size_t>(column)];
            if (coverage == 0)
                continue;
            if (state.clip) {
                coverage = coverage * state.clip->at(x, y) / 255;
                if (coverage == 0)
                    continue;
            }
            Color color = paint.gradient
                ? gradient_color_at(*paint.gradient, static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f)
                : paint.color;
            float const a = static_cast<float>(color.a) * static_cast<float>(coverage) / 255.0f * alpha;
            color.a = static_cast<std::uint8_t>(std::clamp(std::lround(a), 0L, 255L));
            target.blend_pixel(x, y, color);
        }
    }
}

Mask rasterize_in(Context const& context, std::vector<Polygon> const& polygons, FillRule rule)
{
    return rasterize(polygons, rule, 0, 0, context.target.width(), context.target.height());
}

FillRule to_rule(css::FillRule rule)
{
    return rule == css::FillRule::EvenOdd ? FillRule::EvenOdd : FillRule::NonZero;
}

std::vector<Polygon> fill_polygons(std::vector<Polyline> const& lines)
{
    std::vector<Polygon> out;
    for (Polyline const& line : lines) {
        if (line.points.size() >= 3)
            out.push_back(line.points);
    }
    return out;
}

// Fills and strokes a path in user space, as the style says.
float stroke_width_of(State const& state, css::ComputedStyle const& style)
{
    if (style.stroke_width.kind == css::LengthPercent::Kind::Percent)
        return style.stroke_width.value / 100 * diagonal_base(state);
    return resolved(style.stroke_width, diagonal_base(state));
}

// A stroke as the style has it, its width in user units.
StrokeStyle stroke_style_of(State const& state, css::ComputedStyle const& style)
{
    StrokeStyle stroke_style;
    stroke_style.width = stroke_width_of(state, style);
    stroke_style.cap = style.stroke_linecap == css::StrokeLineCap::Round ? LineCap::Round
        : style.stroke_linecap == css::StrokeLineCap::Square             ? LineCap::Square
                                                                         : LineCap::Butt;
    stroke_style.join = style.stroke_linejoin == css::StrokeLineJoin::Round ? LineJoin::Round
        : style.stroke_linejoin == css::StrokeLineJoin::Bevel              ? LineJoin::Bevel
                                                                           : LineJoin::Miter;
    stroke_style.miter_limit = std::max(1.0f, style.stroke_miterlimit);
    if (style.stroke_dasharray)
        stroke_style.dashes = *style.stroke_dasharray;
    stroke_style.dash_offset = style.stroke_dashoffset;
    return stroke_style;
}

void render_viewport(Context& context, State const& state, dom::Element const& element, css::ComputedStyle const& style, float x, float y,
    float width, float height, bool clipped = true);

// --- Markers (SVG 2 §13.8) --------------------------------------------------------

// A vertex of a path and the way the path runs through it, in degrees.
struct MarkerVertex {
    Point at;
    float angle = 0;
};

float angle_of(Point from, Point to)
{
    return std::atan2(to.y - from.y, to.x - from.x) * 180.0f / 3.14159265f;
}

// The direction half way between two, the short way round.
float bisect(float in, float out)
{
    float difference = out - in;
    while (difference > 180)
        difference -= 360;
    while (difference < -180)
        difference += 360;
    return in + difference / 2;
}

// Every vertex of the path with its direction (§13.8.6): a subpath's first
// vertex runs the way its first segment leaves, its last the way its last
// segment arrives, one in between half way; where a subpath is closed, its
// join runs half way between the closing line and the first segment.
std::vector<MarkerVertex> marker_vertices(Path const& path)
{
    struct Leg {
        Point from;
        Point to;
        float out = 0; // the direction it leaves `from`
        float in = 0; // the direction it arrives at `to`
        bool flat = false; // a segment of no length: it has no direction
    };
    std::vector<MarkerVertex> vertices;
    std::vector<Leg> legs;
    std::size_t first_vertex = 0;
    Point pen {};
    Point start {};
    auto const direction = [](Point a, Point b, Point c, Point d, bool leaving) {
        // The first pair of the curve's points, from the end asked, that
        // are apart.
        Point const points[] = { a, b, c, d };
        if (leaving) {
            for (int k = 1; k < 4; ++k) {
                if (points[k].x != a.x || points[k].y != a.y)
                    return angle_of(a, points[k]);
            }
        } else {
            for (int k = 2; k >= 0; --k) {
                if (points[k].x != d.x || points[k].y != d.y)
                    return angle_of(points[k], d);
            }
        }
        return 0.0f;
    };
    auto const finish = [&](bool closed) {
        // The vertices of the subpath just ended, from its legs.
        std::size_t const count = legs.size();
        if (count == 0)
            return;
        for (std::size_t k = 0; k < count; ++k) {
            // A leg of no length takes its neighbours' direction.
            if (legs[k].flat) {
                for (std::size_t other = 1; other < count; ++other) {
                    Leg const& before = legs[(k + count - other) % count];
                    if (!before.flat && (closed || k >= other)) {
                        legs[k].in = legs[k].out = before.in;
                        break;
                    }
                    Leg const& after = legs[(k + other) % count];
                    if (!after.flat && (closed || k + other < count)) {
                        legs[k].in = legs[k].out = after.out;
                        break;
                    }
                }
            }
        }
        vertices[first_vertex].angle = closed ? bisect(legs[count - 1].in, legs[0].out) : legs[0].out;
        for (std::size_t k = 0; k < count; ++k) {
            float const angle = k + 1 < count ? bisect(legs[k].in, legs[k + 1].out) : closed ? bisect(legs[k].in, legs[0].out) : legs[k].in;
            vertices[first_vertex + 1 + k].angle = angle;
        }
        legs.clear();
    };
    bool closed_last = false;
    for (Path::Segment const& segment : path.segments) {
        switch (segment.verb) {
        case Path::Verb::Move:
            finish(false);
            first_vertex = vertices.size();
            vertices.push_back({ segment.p1, 0 });
            pen = start = segment.p1;
            closed_last = false;
            break;
        case Path::Verb::Line:
        case Path::Verb::Cubic: {
            if (closed_last) {
                // A segment after a close begins a subpath where the last began.
                first_vertex = vertices.size();
                vertices.push_back({ start, 0 });
                closed_last = false;
            }
            bool const cubic = segment.verb == Path::Verb::Cubic;
            Point const end = cubic ? segment.p3 : segment.p1;
            if (cubic && segment.continues && !legs.empty()) {
                // More of the curve the segment before began (an arc is
                // several): one leg, ending here.
                legs.back().to = end;
                legs.back().in = direction(pen, segment.p1, segment.p2, end, false);
                vertices.back().at = end;
                pen = end;
                break;
            }
            Leg leg { pen, end };
            if (cubic) {
                leg.out = direction(pen, segment.p1, segment.p2, end, true);
                leg.in = direction(pen, segment.p1, segment.p2, end, false);
                leg.flat = pen.x == end.x && pen.y == end.y && segment.p1.x == pen.x && segment.p1.y == pen.y && segment.p2.x == pen.x
                    && segment.p2.y == pen.y;
            } else {
                leg.flat = pen.x == end.x && pen.y == end.y;
                leg.out = leg.in = leg.flat ? 0.0f : angle_of(pen, end);
            }
            legs.push_back(leg);
            vertices.push_back({ end, 0 });
            pen = end;
            break;
        }
        case Path::Verb::Close: {
            Leg leg { pen, start };
            leg.flat = pen.x == start.x && pen.y == start.y;
            leg.out = leg.in = leg.flat ? 0.0f : angle_of(pen, start);
            legs.push_back(leg);
            vertices.push_back({ start, 0 });
            finish(true);
            pen = start;
            closed_last = true;
            break;
        }
        }
    }
    finish(false);
    return vertices;
}

void draw_markers(Context& context, State const& state, css::ComputedStyle const& style, Path const& path)
{
    if (!style.marker_start && !style.marker_mid && !style.marker_end)
        return;
    if (state.depth > 8)
        return;
    std::vector<MarkerVertex> const vertices = marker_vertices(path);
    float const stroke_width = stroke_width_of(state, style);
    for (std::size_t i = 0; i < vertices.size(); ++i) {
        css::MarkerReference const& reference = i == 0 ? style.marker_start : i + 1 == vertices.size() ? style.marker_end : style.marker_mid;
        if (!reference || context.budget-- <= 0)
            continue;
        std::string const id = reference_of(*reference);
        dom::Element const* const marker = id.empty() ? nullptr : element_by_id(context, id);
        css::ComputedStyle const* const marker_style = marker && marker->is_svg("marker") ? style_of(context, *marker) : nullptr;
        if (!marker_style)
            continue;
        float const em = marker_style->font_size;
        float const width = length_attribute(*marker, "markerWidth", state.viewport_width, em, 3);
        float const height = length_attribute(*marker, "markerHeight", state.viewport_height, em, 3);
        if (width <= 0 || height <= 0)
            continue;
        float const units = trimmed(attribute(*marker, "markerUnits")) == "userSpaceOnUse" ? 1.0f : stroke_width;
        std::string_view const orient = trimmed(attribute(*marker, "orient"));
        float angle = 0;
        if (orient == "auto")
            angle = vertices[i].angle;
        else if (orient == "auto-start-reverse")
            angle = vertices[i].angle + (i == 0 ? 180.0f : 0.0f);
        else if (!orient.empty()) {
            float number = 0;
            Scanner scanner { orient };
            if (scanner.number(number)) {
                std::string_view const unit = orient.substr(scanner.pos);
                angle = unit == "rad" ? number * 180.0f / 3.14159265f : unit == "grad" ? number * 0.9f : number;
            }
        }
        // The reference point, as the marker's own viewport has it.
        std::optional<ViewBox> const box = parse_view_box(attribute(*marker, "viewBox"));
        if (view_box_disables(attribute(*marker, "viewBox")))
            continue;
        Matrix const fitted = view_box_transform(box, parse_aspect_ratio(attribute(*marker, "preserveAspectRatio")), 0, 0, width, height);
        float const box_width = box ? box->width : width;
        float const box_height = box ? box->height : height;
        Point const reference_point = fitted.apply(
            Point { length_attribute(*marker, "refX", box_width, em), length_attribute(*marker, "refY", box_height, em) });
        State inner = state;
        inner.depth = state.depth + 1;
        inner.ctm = Matrix::translate(-reference_point.x, -reference_point.y)
                        .then(Matrix::scale(units, units))
                        .then(Matrix::rotate(angle))
                        .then(Matrix::translate(vertices[i].at.x, vertices[i].at.y))
                        .then(state.ctm);
        inner.opacity = state.opacity * std::clamp(marker_style->opacity, 0.0f, 1.0f);
        render_viewport(context, inner, *marker, *marker_style, 0, 0, width, height,
            marker_style->overflow_x != css::Overflow::Visible && marker_style->overflow_x != css::Overflow::Auto);
    }
}

void draw_path(Context& context, State const& state, css::ComputedStyle const& style, Path const& path, bool markers = false)
{
    if (context.budget-- <= 0)
        return;
    if (style.visibility == css::Visibility::Hidden)
        return;
    std::vector<Polyline> const user_lines = flatten(path, 0.1f / std::max(state.ctm.scale_factor(), 0.001f));
    std::vector<Polygon> const user_polygons = fill_polygons(user_lines);
    std::optional<Box> const bbox = bounds_of(user_polygons);
    auto const fill = [&] {
        if (style.fill.kind == css::SvgPaint::Kind::None)
            return;
        std::vector<Polygon> device;
        for (Polygon const& polygon : user_polygons) {
            Polygon moved;
            moved.reserve(polygon.size());
            for (Point const& p : polygon)
                moved.push_back(state.ctm.apply(p));
            device.push_back(std::move(moved));
        }
        ResolvedPaint const paint = resolve_paint(context, state, style.fill, &style, bbox);
        if (!paint.none)
            paint_mask(context, state, rasterize_in(context, device, to_rule(style.fill_rule)), paint,
                state.opacity * std::clamp(style.fill_opacity, 0.0f, 1.0f));
    };
    // The stroke, built in user space so a transform scales it as it
    // scales the shape, then moved to the device.
    auto const stroke_it = [&] {
        if (style.stroke.kind == css::SvgPaint::Kind::None)
            return;
        StrokeStyle const stroke_style = stroke_style_of(state, style);
        if (stroke_style.width <= 0)
            return;
        std::vector<Polygon> outline = stroke(user_lines, stroke_style);
        for (Polygon& polygon : outline) {
            for (Point& p : polygon)
                p = state.ctm.apply(p);
        }
        ResolvedPaint const paint = resolve_paint(context, state, style.stroke, &style, bbox);
        if (!paint.none)
            paint_mask(context, state, rasterize_in(context, outline, FillRule::NonZero), paint,
                state.opacity * std::clamp(style.stroke_opacity, 0.0f, 1.0f));
    };
    auto const mark = [&] {
        if (markers)
            draw_markers(context, state, style, path);
    };
    // paint-order (§13.9): the parts named first, the rest in the usual order.
    switch (style.paint_order) {
    case css::PaintOrder::Normal:
    case css::PaintOrder::Fill: fill(), stroke_it(), mark(); break;
    case css::PaintOrder::FillMarkers: fill(), mark(), stroke_it(); break;
    case css::PaintOrder::Stroke: stroke_it(), fill(), mark(); break;
    case css::PaintOrder::StrokeMarkers: stroke_it(), mark(), fill(); break;
    case css::PaintOrder::Markers: mark(), fill(), stroke_it(); break;
    case css::PaintOrder::MarkersStroke: mark(), stroke_it(), fill(); break;
    }
}

// --- Shapes ---------------------------------------------------------------------

Path rect_path(float x, float y, float width, float height, float rx, float ry)
{
    Path path;
    if (width <= 0 || height <= 0)
        return path;
    if (rx < 0 && ry < 0) {
        rx = ry = 0;
    } else {
        // One radius given stands for both (§10.2).
        if (rx < 0)
            rx = ry;
        if (ry < 0)
            ry = rx;
    }
    rx = std::min(rx, width / 2);
    ry = std::min(ry, height / 2);
    if (rx <= 0 || ry <= 0) {
        path.move_to(Point { x, y });
        path.line_to(Point { x + width, y });
        path.line_to(Point { x + width, y + height });
        path.line_to(Point { x, y + height });
        path.close();
        return path;
    }
    path.move_to(Point { x + rx, y });
    path.line_to(Point { x + width - rx, y });
    path.arc_to(rx, ry, 0, false, true, Point { x + width, y + ry });
    path.line_to(Point { x + width, y + height - ry });
    path.arc_to(rx, ry, 0, false, true, Point { x + width - rx, y + height });
    path.line_to(Point { x + rx, y + height });
    path.arc_to(rx, ry, 0, false, true, Point { x, y + height - ry });
    path.line_to(Point { x, y + ry });
    path.arc_to(rx, ry, 0, false, true, Point { x + rx, y });
    path.close();
    return path;
}

Path ellipse_path(float cx, float cy, float rx, float ry)
{
    Path path;
    if (rx <= 0 || ry <= 0)
        return path;
    path.move_to(Point { cx + rx, cy });
    path.arc_to(rx, ry, 0, false, true, Point { cx, cy + ry });
    path.arc_to(rx, ry, 0, false, true, Point { cx - rx, cy });
    path.arc_to(rx, ry, 0, false, true, Point { cx, cy - ry });
    path.arc_to(rx, ry, 0, false, true, Point { cx + rx, cy });
    path.close();
    return path;
}

Path points_path(std::string_view text, bool closed)
{
    Path path;
    std::vector<Point> const points = parse_points(text);
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (i == 0)
            path.move_to(points[i]);
        else
            path.line_to(points[i]);
    }
    if (closed && !path.empty())
        path.close();
    return path;
}

// The path of one of the basic shapes, in user units; nullopt for an
// element that is not one.
std::optional<Path> shape_path(State const& state, dom::Element const& element, css::ComputedStyle const* style)
{
    float const em = em_of(style);
    float const vw = state.viewport_width;
    float const vh = state.viewport_height;
    std::string const& name = element.local_name();
    if (name == "path") {
        // The d property, which the attribute is in when there is a style.
        if (style != nullptr)
            return style->svg_geometry().d ? parse_path_data(*style->svg_geometry().d) : Path {};
        return parse_path_data(attribute(element, "d"));
    }
    if (name == "rect") {
        return rect_path(length_attribute(element, "x", vw, em, 0, style), length_attribute(element, "y", vh, em, 0, style),
            length_attribute(element, "width", vw, em, 0, style), length_attribute(element, "height", vh, em, 0, style),
            length_attribute(element, "rx", vw, em, -1, style), length_attribute(element, "ry", vh, em, -1, style));
    }
    if (name == "circle") {
        float const r = length_attribute(element, "r", diagonal_base(state), em, 0, style);
        return ellipse_path(length_attribute(element, "cx", vw, em, 0, style), length_attribute(element, "cy", vh, em, 0, style), r, r);
    }
    if (name == "ellipse") {
        float rx = length_attribute(element, "rx", vw, em, -1, style);
        float ry = length_attribute(element, "ry", vh, em, -1, style);
        if (rx < 0)
            rx = ry;
        if (ry < 0)
            ry = rx;
        return ellipse_path(length_attribute(element, "cx", vw, em, 0, style), length_attribute(element, "cy", vh, em, 0, style), rx, ry);
    }
    if (name == "line") {
        Path path;
        path.move_to(Point { length_attribute(element, "x1", vw, em), length_attribute(element, "y1", vh, em) });
        path.line_to(Point { length_attribute(element, "x2", vw, em), length_attribute(element, "y2", vh, em) });
        return path;
    }
    if (name == "polyline")
        return points_path(attribute(element, "points"), false);
    if (name == "polygon")
        return points_path(attribute(element, "points"), true);
    return std::nullopt;
}

// --- Clip paths -----------------------------------------------------------------

void render_element(Context& context, State state, dom::Element const& element);

// Gathers the device-space fill of every shape inside a <clipPath> — the
// union is the clip — walking <use> and <g> but no further than one clip
// deep, since a clip path may name a clip path of its own.
void clip_polygons(Context& context, State const& state, dom::Element const& element,
    std::vector<std::pair<std::vector<Polygon>, FillRule>>& out, int depth)
{
    if (depth > 8)
        return;
    for (dom::Node const* child : element.children()) {
        if (!child->is_element())
            continue;
        auto const& shape = static_cast<dom::Element const&>(*child);
        css::ComputedStyle const* style = style_of(context, shape);
        if (style && style->display == css::Display::None)
            continue;
        State inner = state;
        inner.ctm = parse_transform(attribute(shape, "transform")).then(state.ctm);
        if (shape.is_svg("use")) {
            std::string const id = reference_of(href_of(shape));
            dom::Element const* const target = id.empty() ? nullptr : element_by_id(context, id);
            if (!target || target == &element)
                continue;
            float const em = em_of(style);
            inner.ctm = Matrix::translate(length_attribute(shape, "x", state.viewport_width, em),
                            length_attribute(shape, "y", state.viewport_height, em))
                            .then(inner.ctm);
            // A used shape: its path, at the use's place.
            if (std::optional<Path> path = shape_path(inner, *target, style_of(context, *target))) {
                State used = inner;
                used.ctm = parse_transform(attribute(*target, "transform")).then(inner.ctm);
                std::vector<Polygon> device;
                for (Polygon& polygon : fill_polygons(flatten(path->transformed(used.ctm))))
                    device.push_back(std::move(polygon));
                css::ComputedStyle const* const used_style = style_of(context, *target);
                out.emplace_back(std::move(device), used_style ? to_rule(used_style->clip_rule) : FillRule::NonZero);
            }
            continue;
        }
        if (shape.is_svg("g")) {
            clip_polygons(context, inner, shape, out, depth + 1);
            continue;
        }
        if (std::optional<Path> path = shape_path(inner, shape, style)) {
            std::vector<Polygon> device;
            for (Polygon& polygon : fill_polygons(flatten(path->transformed(inner.ctm))))
                device.push_back(std::move(polygon));
            out.emplace_back(std::move(device), style ? to_rule(style->clip_rule) : FillRule::NonZero);
        }
    }
}

// The clip an element asks for, intersected with the one in force.
std::shared_ptr<Mask const> clip_for(Context& context, State const& state, dom::Element const& element,
    std::optional<Box> const& bbox)
{
    std::string_view text = attribute(element, "clip-path");
    std::string const id = reference_of(text);
    if (id.empty())
        return state.clip;
    dom::Element const* const clip = element_by_id(context, id);
    if (!clip || !clip->is_svg("clipPath")) {
        // A reference to nothing clips everything away (§14.3.5 — an
        // invalid reference is an error, and the element is not rendered).
        auto nothing = std::make_shared<Mask>();
        return nothing;
    }
    State clip_state = state;
    clip_state.ctm = parse_transform(attribute(*clip, "transform")).then(state.ctm);
    if (ascii_ci_equals(trimmed(attribute(*clip, "clipPathUnits")), "objectBoundingBox")) {
        if (!bbox || bbox->right - bbox->left <= 0 || bbox->bottom - bbox->top <= 0)
            return std::make_shared<Mask>();
        clip_state.ctm = Matrix::scale(bbox->right - bbox->left, bbox->bottom - bbox->top)
                             .then(Matrix::translate(bbox->left, bbox->top))
                             .then(clip_state.ctm);
    }
    std::vector<std::pair<std::vector<Polygon>, FillRule>> shapes;
    clip_polygons(context, clip_state, *clip, shapes, 0);
    // The union of the shapes, each by its own rule, over the whole target.
    auto mask = std::make_shared<Mask>();
    mask->left = 0;
    mask->top = 0;
    mask->width = context.target.width();
    mask->height = context.target.height();
    mask->alpha.assign(static_cast<std::size_t>(mask->width) * static_cast<std::size_t>(mask->height), 0);
    for (auto const& [polygons, rule] : shapes) {
        Mask const piece = rasterize_in(context, polygons, rule);
        for (int row = 0; row < piece.height; ++row) {
            for (int column = 0; column < piece.width; ++column) {
                int const x = piece.left + column;
                int const y = piece.top + row;
                if (x < 0 || y < 0 || x >= mask->width || y >= mask->height)
                    continue;
                std::uint8_t& cell = mask->alpha[static_cast<std::size_t>(y) * static_cast<std::size_t>(mask->width)
                    + static_cast<std::size_t>(x)];
                cell = std::max(cell, piece.alpha[static_cast<std::size_t>(row) * static_cast<std::size_t>(piece.width)
                    + static_cast<std::size_t>(column)]);
            }
        }
    }
    if (state.clip) {
        for (int y = 0; y < mask->height; ++y) {
            for (int x = 0; x < mask->width; ++x) {
                std::uint8_t& cell = mask->alpha[static_cast<std::size_t>(y) * static_cast<std::size_t>(mask->width)
                    + static_cast<std::size_t>(x)];
                cell = static_cast<std::uint8_t>(cell * state.clip->at(x, y) / 255);
            }
        }
    }
    return mask;
}

// A shape's bounding box in user space, for clips and gradients in
// bounding-box units.
std::optional<Box> bbox_of(Path const& path)
{
    return bounds_of(fill_polygons(flatten(path)));
}

// --- Text -----------------------------------------------------------------------

// The text-anchor in force: the nearest ancestor that writes one.
std::string_view text_anchor_of(Context const& context, dom::Element const& element)
{
    // The property, which the attribute is in as a presentation attribute
    // and which is inherited.
    if (css::ComputedStyle const* const style = style_of(context, element)) {
        switch (style->text_anchor) {
        case css::TextAnchor::Start: return "start";
        case css::TextAnchor::Middle: return "middle";
        case css::TextAnchor::End: return "end";
        }
    }
    return "start";
}

// A text node's characters with its whitespace collapsed, as xml:space
// default does: runs of it become one space, and none leads.
std::u32string collapsed_text(std::string const& raw)
{
    std::u32string out;
    bool pending_space = false;
    // UTF-8 to code points, leniently: the tree holds well-formed text.
    for (std::size_t i = 0; i < raw.size();) {
        unsigned char const c = static_cast<unsigned char>(raw[i]);
        char32_t code = c;
        std::size_t length = 1;
        if (c >= 0xF0) {
            length = 4;
            code = c & 0x07u;
        } else if (c >= 0xE0) {
            length = 3;
            code = c & 0x0Fu;
        } else if (c >= 0xC0) {
            length = 2;
            code = c & 0x1Fu;
        }
        for (std::size_t k = 1; k < length && i + k < raw.size(); ++k)
            code = (code << 6) | (static_cast<unsigned char>(raw[i + k]) & 0x3Fu);
        i += length;
        if (code == ' ' || code == '\t' || code == '\n' || code == '\r') {
            pending_space = true;
            continue;
        }
        if (pending_space && !out.empty())
            out.push_back(U' ');
        pending_space = false;
        out.push_back(code);
    }
    return out;
}

// Polygons already in device space, filled with one color.
void fill_with(Bitmap& onto, std::vector<Polygon> const& polygons, Color ink)
{
    std::optional<Box> const box = bounds_of(polygons);
    if (!box || ink.a == 0)
        return;
    int const left = static_cast<int>(std::floor(std::clamp(box->left, 0.0f, static_cast<float>(onto.width()))));
    int const top = static_cast<int>(std::floor(std::clamp(box->top, 0.0f, static_cast<float>(onto.height()))));
    int const right = static_cast<int>(std::ceil(std::clamp(box->right, 0.0f, static_cast<float>(onto.width()))));
    int const bottom = static_cast<int>(std::ceil(std::clamp(box->bottom, 0.0f, static_cast<float>(onto.height()))));
    if (right <= left || bottom <= top)
        return;
    Mask const mask = rasterize(polygons, FillRule::NonZero, left, top, right, bottom);
    for (int y = 0; y < mask.height; ++y) {
        for (int x = 0; x < mask.width; ++x) {
            Color shade = ink;
            shade.a = static_cast<std::uint8_t>((static_cast<int>(ink.a) * mask.at(mask.left + x, mask.top + y) + 127) / 255);
            onto.blend_pixel(mask.left + x, mask.top + y, shade);
        }
    }
}

// A first cut of <text>: the string drawn from its anchor in the font its
// style names, the size and the position through the transform, upright
// whatever the transform turns — a rotated label is drawn level. <tspan>
// children follow on, taking a new position when they write one.
void render_text_element(Context& context, State const& state, dom::Element const& element,
    css::ComputedStyle const& style, Point& pen, bool& pen_set)
{
    if (context.budget-- <= 0)
        return;
    std::vector<float> const xs = parse_numbers(attribute(element, "x"));
    std::vector<float> const ys = parse_numbers(attribute(element, "y"));
    std::vector<float> const dxs = parse_numbers(attribute(element, "dx"));
    std::vector<float> const dys = parse_numbers(attribute(element, "dy"));
    if (!xs.empty())
        pen.x = xs.front();
    if (!ys.empty())
        pen.y = ys.front();
    if (!dxs.empty())
        pen.x += dxs.front();
    if (!dys.empty())
        pen.y += dys.front();
    pen_set = true;
    for (dom::Node const* child : element.children()) {
        if (child->is_element()) {
            auto const& span = static_cast<dom::Element const&>(*child);
            if (!span.is_svg("tspan"))
                continue;
            css::ComputedStyle const* span_style = style_of(context, span);
            if (!span_style || span_style->display == css::Display::None)
                continue;
            render_text_element(context, state, span, *span_style, pen, pen_set);
            continue;
        }
        if (!child->is_text())
            continue;
        // This run: the text node's own words.
        std::u32string const text = collapsed_text(static_cast<dom::Text const&>(*child).data);
        if (text.empty())
            continue;
        text::FontRequest request;
        if (style.font_family)
            request.families = *style.font_family;
        request.weight = style.font_weight;
        request.italic = style.font_style != css::FontStyle::Normal;
        text::FontStack const& fonts = text::FontManager::instance().resolve(request);
        float const scale = state.ctm.scale_factor();
        float const size = style.font_size * scale;
        if (!std::isfinite(size) || size <= 0 || size > 2048)
            continue;
        float const width_device = fonts.measure(text, size);
        std::string_view const anchor = text_anchor_of(context, element);
        float shift = 0; // in user units, along the baseline
        if (anchor == "middle")
            shift = -width_device / scale / 2;
        else if (anchor == "end")
            shift = -width_device / scale;
        if (style.visibility != css::Visibility::Hidden) {
            Point const origin = state.ctm.apply(Point { pen.x + shift, pen.y });
            // Shaped as measured: a paragraph of its own, each glyph at
            // its pen and offset (text/ShapedText.h).
            text::TextShaping shaping;
            shaping.size = size;
            shaping.paragraph = true;
            std::shared_ptr<text::ShapedText const> const shaped = fonts.shape(text, shaping);
            auto const fill = [&](Bitmap& onto, float dx, float dy, Color color) {
                float x = origin.x + dx;
                for (text::PlacedGlyph const& glyph : shaped->glyphs) {
                    bool const designed = glyph.face->designs_every_style();
                    glyph.face->draw_glyph(onto, glyph.glyph, x + glyph.x_offset, origin.y + dy + glyph.y_offset,
                        size, color, style.drawn_bold(designed), style.drawn_slant(designed));
                    x += glyph.advance;
                    x += glyph.word_space;
                }
            };
            // The outline of each glyph the font keeps as contours.
            auto const outline = [&](Bitmap& onto, float dx, float dy, Color color) {
                StrokeStyle pen_style = stroke_style_of(state, style);
                pen_style.width *= scale;
                pen_style.dash_offset *= scale;
                for (float& dash : pen_style.dashes)
                    dash *= scale;
                if (pen_style.width <= 0)
                    return;
                float x = origin.x + dx;
                for (text::PlacedGlyph const& glyph : shaped->glyphs) {
                    text::TrueTypeFont const* const font = glyph.face->truetype_font();
                    if (font && font->units_per_em() > 0) {
                        if (std::optional<text::GlyphOutline> const contours = font->outline(static_cast<std::uint16_t>(glyph.glyph))) {
                            Path const path = glyph_path(*contours, static_cast<double>(size) / font->units_per_em())
                                                  .transformed(Matrix { 1, 0, 0, -1, x + glyph.x_offset, origin.y + dy + glyph.y_offset });
                            fill_with(onto, stroke(flatten(path), pen_style), color);
                        }
                    }
                    x += glyph.advance;
                    x += glyph.word_space;
                }
            };
            bool const filled = style.fill.kind != css::SvgPaint::Kind::None;
            bool const stroked = style.stroke.kind != css::SvgPaint::Kind::None;
            // text-shadow (css-text-decor-4 §7): the text as it is painted,
            // in the shadow's color, the first on top.
            if (style.text_shadow && (filled || stroked)) {
                for (auto it = style.text_shadow->rbegin(); it != style.text_shadow->rend(); ++it) {
                    Color shade = it->current_color ? style.color : it->color;
                    shade.a = static_cast<std::uint8_t>(std::lround(shade.a * std::clamp(state.opacity, 0.0f, 1.0f)));
                    if (shade.a == 0)
                        continue;
                    Bitmap apart(context.target.width(), context.target.height(), Color::rgba(0, 0, 0, 0));
                    Color const ink = Color::rgb(0, 0, 0);
                    if (filled)
                        fill(apart, it->x * scale, it->y * scale, ink);
                    if (stroked)
                        outline(apart, it->x * scale, it->y * scale, ink);
                    std::vector<float> plane(apart.pixels().size() / 4);
                    for (std::size_t i = 0; i < plane.size(); ++i)
                        plane[i] = static_cast<float>(apart.pixels()[i * 4 + 3]) / 255.0f;
                    if (it->blur > 0)
                        paint::gaussian_plane(plane, apart.width(), apart.height(), static_cast<double>(it->blur * scale) / 2);
                    for (int y = 0; y < apart.height(); ++y) {
                        for (int x = 0; x < apart.width(); ++x) {
                            Color drawn = shade;
                            drawn.a = static_cast<std::uint8_t>(std::lround(shade.a
                                * std::clamp(plane[static_cast<std::size_t>(y) * static_cast<std::size_t>(apart.width()) + static_cast<std::size_t>(x)], 0.0f, 1.0f)));
                            context.target.blend_pixel(x, y, drawn);
                        }
                    }
                }
            }
            auto const lay_fill = [&] {
                ResolvedPaint const paint = resolve_paint(context, state, style.fill, &style, std::nullopt);
                if (filled && !paint.none) {
                    Color color = paint.gradient ? gradient_color_at(*paint.gradient, origin.x, origin.y) : paint.color;
                    float const a = static_cast<float>(color.a) * state.opacity * std::clamp(style.fill_opacity, 0.0f, 1.0f);
                    color.a = static_cast<std::uint8_t>(std::clamp(std::lround(a), 0L, 255L));
                    fill(context.target, 0, 0, color);
                }
            };
            auto const lay_stroke = [&] {
                ResolvedPaint const pen_paint = resolve_paint(context, state, style.stroke, &style, std::nullopt);
                if (stroked && !pen_paint.none) {
                    Color color = pen_paint.gradient ? gradient_color_at(*pen_paint.gradient, origin.x, origin.y) : pen_paint.color;
                    float const a = static_cast<float>(color.a) * state.opacity * std::clamp(style.stroke_opacity, 0.0f, 1.0f);
                    color.a = static_cast<std::uint8_t>(std::clamp(std::lround(a), 0L, 255L));
                    outline(context.target, 0, 0, color);
                }
            };
            // paint-order (§13.9): text has no markers to come between.
            if (style.paint_order == css::PaintOrder::Stroke || style.paint_order == css::PaintOrder::StrokeMarkers
                || style.paint_order == css::PaintOrder::MarkersStroke)
                lay_stroke(), lay_fill();
            else
                lay_fill(), lay_stroke();
        }
        pen.x += width_device / scale;
    }
}

// --- Images ---------------------------------------------------------------------

std::optional<Bitmap> decode_embedded(std::vector<std::uint8_t> const& bytes)
{
    if (looks_like_png(bytes))
        return decode_png(bytes);
    if (looks_like_gif(bytes))
        return decode_gif(bytes);
    if (looks_like_jpeg(bytes))
        return decode_jpeg(bytes);
    if (looks_like_bmp(bytes))
        return decode_bmp(bytes);
    return std::nullopt;
}

// A picture whose axes the transform turns, skews or mirrors: `placement`
// goes from its own size to the target's pixels, and `frame` is the box in
// user space it is cut to.
void draw_turned_image(Context& context, State const& state, Bitmap const& picture, Matrix const& placement, float width, float height,
    std::optional<Box> const& frame)
{
    Bitmap const* source = &picture;
    std::shared_ptr<Bitmap const> redrawn;
    if (picture.natural.vector) {
        double const across = std::clamp(std::ceil(static_cast<double>(width) * static_cast<double>(std::hypot(placement.a, placement.b))), 1.0, 4096.0);
        double const down = std::clamp(std::ceil(static_cast<double>(height) * static_cast<double>(std::hypot(placement.c, placement.d))), 1.0, 4096.0);
        redrawn = picture.natural.vector->in_box(width, height, static_cast<int>(across), static_cast<int>(down));
        if (redrawn)
            source = redrawn.get();
    }
    double const sx = static_cast<double>(width) / source->width();
    double const sy = static_cast<double>(height) / source->height();
    std::array<double, 9> const to_target { static_cast<double>(placement.a) * sx, static_cast<double>(placement.c) * sy, static_cast<double>(placement.e),
        static_cast<double>(placement.b) * sx, static_cast<double>(placement.d) * sy, static_cast<double>(placement.f), 0, 0, 1 };
    if (!frame && state.opacity >= 1 && !state.clip) {
        context.target.draw_transformed(*source, to_target, 1);
        return;
    }
    Bitmap scratch(context.target.width(), context.target.height(), Color::rgba(0, 0, 0, 0));
    scratch.draw_transformed(*source, to_target, state.opacity);
    std::optional<Mask> cut;
    if (frame) {
        Path edge;
        edge.move_to(Point { frame->left, frame->top });
        edge.line_to(Point { frame->right, frame->top });
        edge.line_to(Point { frame->right, frame->bottom });
        edge.line_to(Point { frame->left, frame->bottom });
        edge.close();
        std::vector<Polygon> device;
        for (Polygon& polygon : fill_polygons(flatten(edge))) {
            for (Point& p : polygon)
                p = state.ctm.apply(p);
            device.push_back(std::move(polygon));
        }
        cut = rasterize_in(context, device, FillRule::NonZero);
    }
    for (int y = 0; y < scratch.height(); ++y) {
        for (int x = 0; x < scratch.width(); ++x) {
            Color color = scratch.pixel(x, y);
            if (color.a == 0)
                continue;
            float alpha = static_cast<float>(color.a);
            if (state.clip)
                alpha = alpha * static_cast<float>(state.clip->at(x, y)) / 255.0f;
            if (cut)
                alpha = alpha * static_cast<float>(cut->at(x, y)) / 255.0f;
            color.a = static_cast<std::uint8_t>(std::clamp(std::lround(alpha), 0L, 255L));
            context.target.blend_pixel(x, y, color);
        }
    }
}

// <image>: the picture fitted into its box, drawn where the transform puts
// the box's corners.
void render_image(Context& context, State const& state, dom::Element const& element, css::ComputedStyle const& style)
{
    if (context.budget-- <= 0 || style.visibility == css::Visibility::Hidden)
        return;
    std::string_view const href = href_of(element);
    // A picture written into the document is decoded here; one that names a
    // resource is the page's to fetch, and is drawn once the page has it.
    std::optional<Bitmap> decoded;
    std::shared_ptr<Bitmap const> fetched;
    if (context.pictures && *context.pictures)
        fetched = (*context.pictures)(element);
    if (!fetched && href.starts_with("data:")) {
        std::optional<net::Url> const url = net::parse_url(std::string(href));
        if (!url)
            return;
        std::optional<net::DataUrlPayload> const payload = net::parse_data_url(*url);
        if (!payload)
            return;
        if (looks_like_svg(payload->bytes))
            decoded = decode_svg(payload->bytes, 4u << 20);
        else
            decoded = decode_embedded(payload->bytes);
    }
    Bitmap const* picture = decoded ? &*decoded : fetched.get();
    if (!picture || picture->width() <= 0 || picture->height() <= 0)
        return;
    float const em = style.font_size;
    float const x = length_attribute(element, "x", state.viewport_width, em, 0, &style);
    float const y = length_attribute(element, "y", state.viewport_height, em, 0, &style);
    float width = length_attribute(element, "width", state.viewport_width, em, -1, &style);
    float height = length_attribute(element, "height", state.viewport_height, em, -1, &style);
    // The picture's own size, in user units; a vector picture may have been
    // drawn larger than that, or have no size and no ratio at all, and is
    // then as large as its box.
    float const density = picture->natural.density > 0 ? picture->natural.density : 1;
    float own_width = static_cast<float>(picture->width()) / density;
    float own_height = static_cast<float>(picture->height()) / density;
    bool const boundless = picture->natural.vector && !picture->natural.ratio;
    if (width < 0 && height < 0) {
        width = own_width;
        height = own_height;
    } else if (width < 0) {
        width = boundless ? own_width : height * own_width / own_height;
    } else if (height < 0) {
        height = boundless ? own_height : width * own_height / own_width;
    }
    if (width <= 0 || height <= 0)
        return;
    if (boundless && !picture->natural.width)
        own_width = width;
    if (boundless && !picture->natural.height)
        own_height = height;
    // The picture keeps its ratio inside the box, centered (xMidYMid meet).
    AspectRatio const ratio = parse_aspect_ratio(attribute(element, "preserveAspectRatio"));
    ViewBox const natural { 0, 0, own_width, own_height };
    Matrix const placement = view_box_transform(natural, ratio, x, y, width, height).then(state.ctm);
    Point const a = placement.apply(Point { 0, 0 });
    Point const b = placement.apply(Point { natural.width, natural.height });
    // A transform that overflowed puts the picture nowhere.
    for (float const v : { a.x, a.y, b.x, b.y }) {
        if (!std::isfinite(v) || std::abs(v) > 1.0e6f)
            return;
    }
    if (std::abs(placement.b) > 1e-6f || std::abs(placement.c) > 1e-6f || placement.a < 0 || placement.d < 0) {
        draw_turned_image(context, state, *picture, placement, own_width, own_height, ratio.none ? std::nullopt : std::optional<Box>(Box { x, y, x + width, y + height }));
        return;
    }
    int const left = static_cast<int>(std::lround(std::min(a.x, b.x)));
    int const top = static_cast<int>(std::lround(std::min(a.y, b.y)));
    int const right = static_cast<int>(std::lround(std::max(a.x, b.x)));
    int const bottom = static_cast<int>(std::lround(std::max(a.y, b.y)));
    if (right <= left || bottom <= top)
        return;
    std::shared_ptr<Bitmap const> redrawn;
    if (picture->natural.vector) {
        if (boundless) {
            redrawn = picture->natural.vector->in_box(own_width, own_height, right - left, bottom - top);
        } else {
            // Drawn in its own proportions at the larger of the two scales,
            // for the box to stretch.
            float const zoom = std::max(static_cast<float>(right - left) / own_width, static_cast<float>(bottom - top) / own_height);
            redrawn = picture->natural.vector->at(std::max(1, static_cast<int>(std::lround(std::min(own_width * zoom, 4096.0f)))),
                std::max(1, static_cast<int>(std::lround(std::min(own_height * zoom, 4096.0f)))));
        }
        if (redrawn)
            picture = redrawn.get();
    }
    std::optional<Rect> const saved = context.target.clip();
    if (!ratio.none) {
        // Whatever the picture's box spills past the element's box is cut.
        Point const c0 = state.ctm.apply(Point { x, y });
        Point const c1 = state.ctm.apply(Point { x + width, y + height });
        for (float const v : { c0.x, c0.y, c1.x, c1.y }) {
            if (!std::isfinite(v) || std::abs(v) > 1.0e6f)
                return;
        }
        Rect box { static_cast<int>(std::lround(std::min(c0.x, c1.x))), static_cast<int>(std::lround(std::min(c0.y, c1.y))), 0, 0 };
        box.width = static_cast<int>(std::lround(std::max(c0.x, c1.x))) - box.x;
        box.height = static_cast<int>(std::lround(std::max(c0.y, c1.y))) - box.y;
        if (saved) {
            int const l = std::max(box.x, saved->x);
            int const t = std::max(box.y, saved->y);
            int const r = std::min(box.right(), saved->right());
            int const bt = std::min(box.bottom(), saved->bottom());
            box = Rect { l, t, std::max(0, r - l), std::max(0, bt - t) };
        }
        context.target.set_clip(box);
    }
    if (state.opacity >= 1 && !state.clip) {
        context.target.draw_scaled(*picture, Rect { left, top, right - left, bottom - top });
    } else {
        // Faded or clipped: through a scratch the size of the box.
        Bitmap scratch(right - left, bottom - top, Color::rgba(0, 0, 0, 0));
        scratch.draw_scaled(*picture, Rect { 0, 0, right - left, bottom - top });
        for (int yy = 0; yy < scratch.height(); ++yy) {
            for (int xx = 0; xx < scratch.width(); ++xx) {
                Color color = scratch.pixel(xx, yy);
                float alpha = static_cast<float>(color.a) * state.opacity;
                if (state.clip)
                    alpha = alpha * static_cast<float>(state.clip->at(left + xx, top + yy)) / 255.0f;
                color.a = static_cast<std::uint8_t>(std::clamp(std::lround(alpha), 0L, 255L));
                context.target.blend_pixel(left + xx, top + yy, color);
            }
        }
    }
    context.target.set_clip(saved);
}

// --- The tree -------------------------------------------------------------------

void render_children(Context& context, State const& state, dom::Element const& element)
{
    for (dom::Node const* child : element.children()) {
        if (child->is_element())
            render_element(context, state, static_cast<dom::Element const&>(*child));
    }
}

// A nested viewport: <svg> inside the document, or a <symbol> or <svg>
// reached through <use>. Its content is fitted by its viewBox and clipped
// to the viewport's rectangle.
void render_viewport(Context& context, State const& state, dom::Element const& element,
    css::ComputedStyle const& style, float x, float y, float width, float height, bool clipped)
{
    if (width <= 0 || height <= 0)
        return;
    std::optional<ViewBox> const box = parse_view_box(attribute(element, "viewBox"));
    AspectRatio const ratio = parse_aspect_ratio(attribute(element, "preserveAspectRatio"));
    State inner = state;
    inner.ctm = view_box_transform(box, ratio, x, y, width, height).then(state.ctm);
    inner.viewport_width = box ? box->width : width;
    inner.viewport_height = box ? box->height : height;
    (void)style;
    // Clipped to the viewport's rectangle, as the user-agent rules for a
    // nested viewport say; the style's overflow is not consulted, since
    // no user-agent rule of ours sets it and the initial value is visible.
    // (A marker says for itself whether it is clipped.)
    if (clipped) {
        Path frame;
        frame.move_to(Point { x, y });
        frame.line_to(Point { x + width, y });
        frame.line_to(Point { x + width, y + height });
        frame.line_to(Point { x, y + height });
        frame.close();
        std::vector<Polygon> device;
        for (Polygon& polygon : fill_polygons(flatten(frame))) {
            for (Point& p : polygon)
                p = state.ctm.apply(p);
            device.push_back(std::move(polygon));
        }
        auto mask = std::make_shared<Mask>(rasterize_in(context, device, FillRule::NonZero));
        if (mask->empty())
            return;
        if (state.clip) {
            for (int row = 0; row < mask->height; ++row) {
                for (int column = 0; column < mask->width; ++column) {
                    std::uint8_t& cell = mask->alpha[static_cast<std::size_t>(row) * static_cast<std::size_t>(mask->width)
                        + static_cast<std::size_t>(column)];
                    cell = static_cast<std::uint8_t>(cell * state.clip->at(mask->left + column, mask->top + row) / 255);
                }
            }
        }
        inner.clip = std::move(mask);
    }
    render_children(context, inner, element);
}

void render_use(Context& context, State const& state, dom::Element const& element, css::ComputedStyle const& style)
{
    if (state.depth > 16)
        return;
    std::string const id = reference_of(href_of(element));
    if (id.empty())
        return;
    dom::Element const* const target = element_by_id(context, id);
    if (!target || target == &element)
        return;
    // A use may not reach an ancestor of itself: that is a cycle.
    for (dom::Node const* node = element.parent(); node; node = node->parent()) {
        if (node == target)
            return;
    }
    float const em = style.font_size;
    State inner = state;
    inner.depth = state.depth + 1;
    inner.ctm = Matrix::translate(length_attribute(element, "x", state.viewport_width, em),
                    length_attribute(element, "y", state.viewport_height, em))
                    .then(state.ctm);
    css::ComputedStyle const* target_style = style_of(context, *target);
    if (target->is_svg("symbol") || target->is_svg("svg")) {
        float const width = length_attribute(element, "width", state.viewport_width, em,
            length_attribute(*target, "width", state.viewport_width, em, state.viewport_width, target_style));
        float const height = length_attribute(element, "height", state.viewport_height, em,
            length_attribute(*target, "height", state.viewport_height, em, state.viewport_height, target_style));
        if (!target_style)
            return;
        // The symbol's own transform, then the use's.
        inner.ctm = element_transform(context, inner, *target, target_style).then(inner.ctm);
        inner.opacity *= std::clamp(target_style->opacity, 0.0f, 1.0f);
        render_viewport(context, inner, *target, *target_style, 0, 0, width, height);
        return;
    }
    render_element(context, inner, *target);
}

// --- Filters, masks and groups drawn as one -------------------------------------

// The numbers of a list attribute, as many as can be read.
std::vector<float> number_list(std::string_view text)
{
    std::vector<float> out;
    Scanner scanner { text };
    scanner.skip_space();
    float value = 0;
    while (!scanner.at_end() && scanner.number(value)) {
        out.push_back(value);
        scanner.skip_separator();
    }
    return out;
}

float number_attribute(dom::Element const& element, std::string_view name, float fallback)
{
    std::vector<float> const read = number_list(attribute(element, name));
    return read.empty() ? fallback : read[0];
}

// The pixels a rectangle of user space lands on.
paint::PixelRect device_rect(Matrix const& ctm, float x, float y, float width, float height)
{
    float left = 0;
    float top = 0;
    float right = 0;
    float bottom = 0;
    bool first = true;
    for (Point const corner : { Point { x, y }, Point { x + width, y }, Point { x, y + height }, Point { x + width, y + height } }) {
        Point const p = ctm.apply(corner);
        left = first ? p.x : std::min(left, p.x);
        top = first ? p.y : std::min(top, p.y);
        right = first ? p.x : std::max(right, p.x);
        bottom = first ? p.y : std::max(bottom, p.y);
        first = false;
    }
    auto const near = [](float v) { return static_cast<int>(std::lround(std::clamp(v, -1.0e6f, 1.0e6f))); };
    return { near(left), near(top), near(right), near(bottom) };
}

// What the lengths of a filter are measured in and against.
struct FilterSpace {
    Box bbox;
    Matrix ctm;
    float viewport_width = 0;
    float viewport_height = 0;
};

// x, y, width or height of a filter or one of its primitives, in user
// space: a fraction of the bounding box, or a length.
std::optional<float> filter_length(dom::Element const& element, std::string_view name, bool of_box, FilterSpace const& space, float em)
{
    std::string_view const text = attribute(element, name);
    if (text.empty())
        return std::nullopt;
    bool const across = name == "x" || name == "width";
    float const start = across ? space.bbox.left : space.bbox.top;
    float const size = across ? space.bbox.right - space.bbox.left : space.bbox.bottom - space.bbox.top;
    std::optional<float> const value = parse_length(text, of_box ? 1.0f : across ? space.viewport_width : space.viewport_height, em);
    if (!value || !of_box)
        return value;
    return name == "x" || name == "y" ? start + *value * size : *value * size;
}

paint::TransferFunction transfer_function(dom::Element const& element)
{
    using Kind = paint::TransferFunction::Kind;
    paint::TransferFunction out;
    std::string_view const type = attribute(element, "type");
    out.kind = type == "table" ? Kind::Table : type == "discrete" ? Kind::Discrete : type == "linear" ? Kind::Linear : type == "gamma" ? Kind::Gamma : Kind::Identity;
    out.table = number_list(attribute(element, "tableValues"));
    out.slope = number_attribute(element, "slope", 1);
    out.intercept = number_attribute(element, "intercept", 0);
    out.amplitude = number_attribute(element, "amplitude", 1);
    out.exponent = number_attribute(element, "exponent", 1);
    out.offset = number_attribute(element, "offset", 0);
    return out;
}

// Whether a color was written with currentcolor somewhere inside it, which
// the computed color no longer tells.
bool names_current_color(dom::Element const& element, std::string_view property)
{
    for (std::string_view const name : { property, std::string_view("style") }) {
        std::string text(attribute(element, name));
        for (char& c : text)
            c = c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c;
        if (text.find("currentcolor") != std::string::npos)
            return true;
    }
    return false;
}

bool has_element_child(dom::Element const& element)
{
    for (dom::Node const* const child : element.children()) {
        if (child->is_element())
            return true;
    }
    return false;
}

// A <filter> element (filter-effects-1 §8), its steps those inside `steps`,
// added after what the graph holds. False when the filter is in error or holds nothing, and
// the element it is on is not rendered.
bool append_filter(paint::FilterGraph& graph, dom::Element const& filter, dom::Element const& steps, FilterSpace const& space, StyleOf const& style_of)
{
    using Step = paint::FilterStep;
    using Kind = Step::Kind;
    float const em = [&] {
        css::ComputedStyle const* const style = style_of(filter);
        return style ? style->font_size : 16.0f;
    }();
    bool const region_of_box = attribute(filter, "filterUnits") != "userSpaceOnUse";
    bool const lengths_of_box = attribute(filter, "primitiveUnits") == "objectBoundingBox";
    float const box_width = space.bbox.right - space.bbox.left;
    float const box_height = space.bbox.bottom - space.bbox.top;
    if ((region_of_box || lengths_of_box) && (box_width <= 0 || box_height <= 0))
        return false;
    float const region_x = filter_length(filter, "x", region_of_box, space, em)
                               .value_or(region_of_box ? space.bbox.left - box_width / 10 : -space.viewport_width / 10);
    float const region_y = filter_length(filter, "y", region_of_box, space, em)
                               .value_or(region_of_box ? space.bbox.top - box_height / 10 : -space.viewport_height / 10);
    float const region_width = filter_length(filter, "width", region_of_box, space, em).value_or((region_of_box ? box_width : space.viewport_width) * 1.2f);
    float const region_height = filter_length(filter, "height", region_of_box, space, em).value_or((region_of_box ? box_height : space.viewport_height) * 1.2f);
    if (region_width <= 0 || region_height <= 0)
        return false;
    paint::PixelRect const region = device_rect(space.ctm, region_x, region_y, region_width, region_height);

    // The source is what the graph has made so far, cut to the region; its
    // alpha is worked out when a step asks for it.
    Step source;
    source.inputs = { graph.empty() ? Step::source_graphic : static_cast<int>(graph.size()) - 1 };
    source.region = region;
    graph.push_back(std::move(source));
    int const source_graphic = static_cast<int>(graph.size()) - 1;
    int source_alpha = Step::nothing;
    int previous = source_graphic;
    std::unordered_map<std::string, int> results;
    double const a = static_cast<double>(space.ctm.a);
    double const b = static_cast<double>(space.ctm.b);
    double const c = static_cast<double>(space.ctm.c);
    double const d = static_cast<double>(space.ctm.d);
    double const unit_x = lengths_of_box ? static_cast<double>(box_width) : 1.0;
    double const unit_y = lengths_of_box ? static_cast<double>(box_height) : 1.0;
    bool any = false;
    for (dom::Node const* const child : steps.children()) {
        if (!child->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*child);
        if (element.namespace_uri() != dom::ns::svg)
            continue;
        std::string const& name = element.local_name();
        css::ComputedStyle const* const style = style_of(element);
        Step step;
        step.linear = !style || style->color_interpolation_filters != css::SvgColorSpace::Srgb;
        auto const input = [&](dom::Element const& from, std::string_view which) {
            std::string const text(trimmed(attribute(from, which)));
            if (text == "SourceGraphic")
                return source_graphic;
            if (text == "SourceAlpha") {
                if (source_alpha == Step::nothing) {
                    Step alpha;
                    alpha.kind = Kind::ColorMatrix;
                    alpha.inputs = { source_graphic };
                    alpha.matrix[18] = 1;
                    graph.push_back(std::move(alpha));
                    source_alpha = static_cast<int>(graph.size()) - 1;
                }
                return source_alpha;
            }
            if (text == "BackgroundImage" || text == "BackgroundAlpha" || text == "FillPaint" || text == "StrokePaint")
                return Step::nothing;
            auto const found = results.find(text);
            return text.empty() || found == results.end() ? previous : found->second;
        };
        // One number for both axes, or one for each.
        auto const pair = [&](std::string_view which, float fallback) {
            std::vector<float> const read = number_list(attribute(element, which));
            float const x = read.empty() ? fallback : read[0];
            return std::pair { static_cast<double>(x), static_cast<double>(read.size() > 1 ? read[1] : x) };
        };
        auto const flood = [&] {
            if (!style)
                return;
            css::SvgGeometry const& geometry = style->svg_geometry();
            step.color = geometry.flood_color_current ? style->color : geometry.flood_color;
            step.tainted = geometry.flood_color_current || names_current_color(element, "flood-color");
            step.opacity = geometry.flood_opacity;
        };
        bool reads = true;
        if (name == "feGaussianBlur") {
            step.kind = Kind::Blur;
            std::tie(step.x_amount, step.y_amount) = pair("stdDeviation", 0);
            if (step.x_amount < 0 || step.y_amount < 0)
                step.x_amount = step.y_amount = 0;
        } else if (name == "feDropShadow") {
            step.kind = Kind::DropShadow;
            std::tie(step.x_amount, step.y_amount) = pair("stdDeviation", 2);
            step.x_amount = std::max(0.0, step.x_amount);
            step.y_amount = std::max(0.0, step.y_amount);
            step.dx = static_cast<double>(number_attribute(element, "dx", 2));
            step.dy = static_cast<double>(number_attribute(element, "dy", 2));
            flood();
        } else if (name == "feOffset") {
            step.kind = Kind::Offset;
            step.dx = static_cast<double>(number_attribute(element, "dx", 0));
            step.dy = static_cast<double>(number_attribute(element, "dy", 0));
        } else if (name == "feFlood") {
            step.kind = Kind::Flood;
            flood();
            reads = false;
        } else if (name == "feColorMatrix") {
            step.kind = Kind::ColorMatrix;
            std::string_view const type = attribute(element, "type");
            std::vector<float> const values = number_list(attribute(element, "values"));
            if (type == "saturate")
                step.matrix = paint::saturate_matrix(values.empty() ? 1 : values[0]);
            else if (type == "hueRotate")
                step.matrix = paint::hue_rotate_matrix(values.empty() ? 0 : values[0]);
            else if (type == "luminanceToAlpha")
                step.matrix = paint::luminance_to_alpha_matrix();
            else if (values.size() == 20)
                std::copy(values.begin(), values.end(), step.matrix.begin());
            else
                step.kind = Kind::Pass;
        } else if (name == "feComponentTransfer") {
            step.kind = Kind::ComponentTransfer;
            for (dom::Node const* const part : element.children()) {
                if (!part->is_element())
                    continue;
                auto const& function = static_cast<dom::Element const&>(*part);
                constexpr std::string_view names[4] = { "feFuncR", "feFuncG", "feFuncB", "feFuncA" };
                for (std::size_t k = 0; k < 4; ++k) {
                    if (function.is_svg(names[k]))
                        step.functions[k] = transfer_function(function);
                }
            }
        } else if (name == "feConvolveMatrix") {
            step.kind = Kind::Convolve;
            auto const order = pair("order", 3);
            step.columns = static_cast<int>(std::clamp(order.first, 0.0, 64.0));
            step.rows = static_cast<int>(std::clamp(order.second, 0.0, 64.0));
            step.kernel = number_list(attribute(element, "kernelMatrix"));
            if (step.columns <= 0 || step.rows <= 0 || step.kernel.size() != static_cast<std::size_t>(step.columns * step.rows))
                return false;
            float sum = 0;
            for (float const weight : step.kernel)
                sum += weight;
            step.divisor = number_attribute(element, "divisor", 0);
            if (step.divisor == 0)
                step.divisor = sum != 0 ? sum : 1;
            step.bias = number_attribute(element, "bias", 0);
            step.target_x = static_cast<int>(number_attribute(element, "targetX", static_cast<float>(step.columns / 2)));
            step.target_y = static_cast<int>(number_attribute(element, "targetY", static_cast<float>(step.rows / 2)));
            if (step.target_x < 0 || step.target_x >= step.columns || step.target_y < 0 || step.target_y >= step.rows)
                return false;
            std::string_view const edge = attribute(element, "edgeMode");
            step.edge = edge == "none" ? Step::Edge::None : edge == "wrap" ? Step::Edge::Wrap : Step::Edge::Duplicate;
            step.preserve_alpha = attribute(element, "preserveAlpha") == "true";
        } else if (name == "feTurbulence") {
            step.kind = Kind::Turbulence;
            std::tie(step.frequency_x, step.frequency_y) = pair("baseFrequency", 0);
            step.octaves = std::clamp(static_cast<int>(number_attribute(element, "numOctaves", 1)), 0, 16);
            step.seed = std::lround(std::clamp(static_cast<double>(number_attribute(element, "seed", 0)), -2.0e9, 2.0e9));
            step.stitch = attribute(element, "stitchTiles") == "stitch";
            step.fractal = attribute(element, "type") == "fractalNoise";
            if (step.frequency_x < 0 || step.frequency_y < 0)
                return false;
            reads = false;
        } else if (name == "feMorphology") {
            step.kind = Kind::Morphology;
            std::tie(step.x_amount, step.y_amount) = pair("radius", 0);
            step.dilate = attribute(element, "operator") == "dilate";
        } else if (name == "feMerge") {
            step.kind = Kind::Merge;
            reads = false;
            for (dom::Node const* const part : element.children()) {
                if (part->is_element() && static_cast<dom::Element const&>(*part).is_svg("feMergeNode"))
                    step.inputs.push_back(input(static_cast<dom::Element const&>(*part), "in"));
            }
        } else if (name == "feComposite") {
            step.kind = Kind::Composite;
            std::string_view const op = attribute(element, "operator");
            using Operator = Step::Operator;
            step.op = op == "in" ? Operator::In : op == "out" ? Operator::Out : op == "atop" ? Operator::Atop : op == "xor" ? Operator::Xor
                : op == "lighter" ? Operator::Lighter : op == "arithmetic" ? Operator::Arithmetic : Operator::Over;
            step.k = { number_attribute(element, "k1", 0), number_attribute(element, "k2", 0), number_attribute(element, "k3", 0), number_attribute(element, "k4", 0) };
        } else if (name == "feBlend") {
            step.kind = Kind::Blend;
            std::string_view const mode = attribute(element, "mode");
            step.mode = mode.empty() ? "normal" : std::string(mode);
        } else if (name == "feDisplacementMap") {
            step.kind = Kind::Displacement;
            step.x_amount = step.y_amount = static_cast<double>(number_attribute(element, "scale", 0));
            auto const channel = [&](std::string_view which) {
                std::string_view const text = attribute(element, which);
                return text == "R" ? 0 : text == "G" ? 1 : text == "B" ? 2 : 3;
            };
            step.x_channel = channel("xChannelSelector");
            step.y_channel = channel("yChannelSelector");
        } else if (name == "feTile") {
            step.kind = Kind::Tile;
        } else if (name == "feDiffuseLighting" || name == "feSpecularLighting") {
            step.kind = Kind::Lighting;
            step.specular = name == "feSpecularLighting";
            step.surface_scale = number_attribute(element, "surfaceScale", 1);
            step.constant = number_attribute(element, step.specular ? "specularConstant" : "diffuseConstant", 1);
            step.shininess = number_attribute(element, "specularExponent", 1);
            if (style) {
                css::SvgGeometry const& geometry = style->svg_geometry();
                step.color = geometry.lighting_color_current ? style->color : geometry.lighting_color;
                step.tainted = geometry.lighting_color_current || names_current_color(element, "lighting-color");
            }
            bool light = false;
            for (dom::Node const* const part : element.children()) {
                if (!part->is_element() || light)
                    continue;
                auto const& source_element = static_cast<dom::Element const&>(*part);
                auto const place = [&](std::string_view x, std::string_view y, std::string_view z) {
                    Point const p = space.ctm.apply(Point { number_attribute(source_element, x, 0), number_attribute(source_element, y, 0) });
                    return std::array<double, 3> { static_cast<double>(p.x), static_cast<double>(p.y),
                        static_cast<double>(number_attribute(source_element, z, 0) * space.ctm.scale_factor()) };
                };
                if (source_element.is_svg("feDistantLight")) {
                    light = true;
                    constexpr double degree = 3.14159265358979323846 / 180.0;
                    canvas::SineCosine const azimuth = canvas::sine_cosine(static_cast<double>(number_attribute(source_element, "azimuth", 0)) * degree);
                    canvas::SineCosine const elevation = canvas::sine_cosine(static_cast<double>(number_attribute(source_element, "elevation", 0)) * degree);
                    step.position = { azimuth.cosine * elevation.cosine, azimuth.sine * elevation.cosine, elevation.sine };
                } else if (source_element.is_svg("fePointLight")) {
                    light = true;
                    step.light = Step::Light::Point;
                    step.position = place("x", "y", "z");
                } else if (source_element.is_svg("feSpotLight")) {
                    light = true;
                    step.light = Step::Light::Spot;
                    step.position = place("x", "y", "z");
                    step.points_at = place("pointsAtX", "pointsAtY", "pointsAtZ");
                    step.focus = static_cast<double>(number_attribute(source_element, "specularExponent", 1));
                    if (!attribute(source_element, "limitingConeAngle").empty())
                        step.cone = canvas::sine_cosine(std::abs(static_cast<double>(number_attribute(source_element, "limitingConeAngle", 0))) * 3.14159265358979323846 / 180.0).cosine;
                }
            }
            if (!light)
                return false;
        } else if (name == "feImage") {
            step.kind = Kind::Pass;
            step.inputs = { Step::nothing };
            reads = false;
        } else {
            continue;
        }
        any = true;
        if (reads) {
            step.inputs.push_back(input(element, "in"));
            if (name == "feComposite" || name == "feBlend" || name == "feDisplacementMap")
                step.inputs.push_back(input(element, "in2"));
        }
        for (int const from : step.inputs)
            step.tainted = step.tainted || (from >= 0 && graph[static_cast<std::size_t>(from)].tainted);
        if (step.kind == Kind::Displacement && step.inputs[1] >= 0 && graph[static_cast<std::size_t>(step.inputs[1])].tainted)
            step.kind = Kind::Pass;
        step.x_amount *= unit_x;
        step.y_amount *= unit_y;
        step.dx *= unit_x;
        step.dy *= unit_y;
        step = std::move(paint::transformed(paint::FilterGraph { std::move(step) }, a, b, c, d).front());
        // The primitive's own region: the filter's where it says nothing.
        std::optional<float> const x = filter_length(element, "x", lengths_of_box, space, em);
        std::optional<float> const y = filter_length(element, "y", lengths_of_box, space, em);
        std::optional<float> const width = filter_length(element, "width", lengths_of_box, space, em);
        std::optional<float> const height = filter_length(element, "height", lengths_of_box, space, em);
        float const step_x = x.value_or(region_x);
        float const step_y = y.value_or(region_y);
        float const step_width = std::max(0.0f, width.value_or(region_width));
        float const step_height = std::max(0.0f, height.value_or(region_height));
        step.region = x || y || width || height ? region.intersected(device_rect(space.ctm, step_x, step_y, step_width, step_height)) : region;
        if (step.kind == Kind::Tile && !step.inputs.empty() && step.inputs[0] >= 0) {
            // What is repeated is the region of the step it reads.
            paint::PixelRect const tile = graph[static_cast<std::size_t>(step.inputs[0])].region.value_or(region);
            step.tile = { static_cast<double>(tile.left), static_cast<double>(tile.top), static_cast<double>(tile.right - tile.left), static_cast<double>(tile.bottom - tile.top) };
        }
        if (step.kind == Kind::Turbulence) {
            step.tile = { static_cast<double>(step_x), static_cast<double>(step_y), static_cast<double>(step_width), static_cast<double>(step_height) };
            if (std::optional<Matrix> const inverse = space.ctm.inverse())
                step.to_user = { static_cast<double>(inverse->a), static_cast<double>(inverse->b), static_cast<double>(inverse->c), static_cast<double>(inverse->d),
                    static_cast<double>(inverse->e), static_cast<double>(inverse->f) };
        }
        graph.push_back(std::move(step));
        previous = static_cast<int>(graph.size()) - 1;
        std::string const result(trimmed(attribute(element, "result")));
        if (!result.empty())
            results[result] = previous;
    }
    return any;
}

// A list of filter functions and references as one graph, its lengths in
// the pixels `space` maps to. Nullopt when a filter it names is in error.
std::optional<paint::FilterGraph> graph_of(css::FilterList const& filters, Color current, FilterSpace const& space, StyleOf const& style_of,
    std::function<dom::Element const*(std::string const&)> const& by_id)
{
    paint::FilterGraph graph;
    for (css::FilterFunction const& function : filters) {
        if (function.kind == css::FilterFunction::Kind::Reference) {
            std::string const id = reference_of(function.reference);
            dom::Element const* const filter = id.empty() ? nullptr : by_id(id);
            // A reference to no filter leaves the element as it is.
            if (!filter || !filter->is_svg("filter"))
                return paint::FilterGraph {};
            // A filter with no steps of its own takes those of the one its
            // href names.
            dom::Element const* steps = filter;
            for (int hops = 0; hops < 8 && !has_element_child(*steps); ++hops) {
                std::string const next = reference_of(href_of(*steps));
                dom::Element const* const named = next.empty() ? nullptr : by_id(next);
                if (!named || !named->is_svg("filter"))
                    break;
                steps = named;
            }
            if (!append_filter(graph, *filter, *steps, space, style_of))
                return std::nullopt;
            continue;
        }
        std::size_t const before = graph.size();
        paint::append_function(graph, function, current);
        if (graph.size() > before) {
            graph.back() = std::move(paint::transformed(paint::FilterGraph { std::move(graph.back()) }, static_cast<double>(space.ctm.a),
                static_cast<double>(space.ctm.b), static_cast<double>(space.ctm.c), static_cast<double>(space.ctm.d)).front());
        }
    }
    return graph;
}

// What was drawn on a plane of its own, as a layer no larger than its ink.
paint::PlacedLayer ink_of(Bitmap const& plane)
{
    paint::PlacedLayer out;
    std::vector<std::uint8_t> const& pixels = plane.pixels();
    int const width = plane.width();
    int const height = plane.height();
    int left = width;
    int right = 0;
    int top = height;
    int bottom = 0;
    for (int y = 0; y < height; ++y) {
        std::uint8_t const* const row = pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
        for (int x = 0; x < width; ++x) {
            if (row[x * 4 + 3] == 0)
                continue;
            left = std::min(left, x);
            right = std::max(right, x + 1);
            top = std::min(top, y);
            bottom = y + 1;
        }
    }
    if (right <= left)
        return out;
    out.left = left;
    out.top = top;
    out.width = right - left;
    out.height = bottom - top;
    out.rgba.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) * 4u);
    for (int y = top; y < bottom; ++y) {
        std::uint8_t const* const row = pixels.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width) * 4u;
        for (int x = left; x < right; ++x) {
            float* const to = out.at(x, y);
            float const alpha = static_cast<float>(row[x * 4 + 3]) / 255.0f;
            for (int k = 0; k < 3; ++k)
                to[k] = static_cast<float>(row[x * 4 + k]) / 255.0f * alpha;
            to[3] = alpha;
        }
    }
    return out;
}

void draw_element(Context& context, State& state, dom::Element const& element, css::ComputedStyle const& style, bool own_clip);

// How much of each pixel a <mask> lets show (css-masking-1 §7), over the
// whole of the target. False when it cannot be drawn and is ignored.
bool mask_of(Context& context, State const& state, dom::Element const& element, dom::Element const& mask, std::vector<float>& coverage)
{
    if (std::find(context.masks.begin(), context.masks.end(), &mask) != context.masks.end() || context.masks.size() > 8)
        return false;
    std::int64_t const area = static_cast<std::int64_t>(context.target.width()) * context.target.height();
    if (context.group_pixels < area)
        return false;
    context.group_pixels -= area;
    StyleOf const styles = [&context](dom::Element const& of) { return style_of(context, of); };
    FilterSpace const space { local_bbox(element, state.viewport_width, state.viewport_height, styles, 0), state.ctm, state.viewport_width, state.viewport_height };
    css::ComputedStyle const* const style = style_of(context, mask);
    float const em = em_of(style);
    float const box_width = space.bbox.right - space.bbox.left;
    float const box_height = space.bbox.bottom - space.bbox.top;
    bool const region_of_box = attribute(mask, "maskUnits") != "userSpaceOnUse";
    float const x = filter_length(mask, "x", region_of_box, space, em).value_or(region_of_box ? space.bbox.left - box_width / 10 : -space.viewport_width / 10);
    float const y = filter_length(mask, "y", region_of_box, space, em).value_or(region_of_box ? space.bbox.top - box_height / 10 : -space.viewport_height / 10);
    float const width = filter_length(mask, "width", region_of_box, space, em).value_or((region_of_box ? box_width : space.viewport_width) * 1.2f);
    float const height = filter_length(mask, "height", region_of_box, space, em).value_or((region_of_box ? box_height : space.viewport_height) * 1.2f);
    coverage.assign(static_cast<std::size_t>(area), 0.0f);
    if (width <= 0 || height <= 0)
        return true;
    Bitmap plane(context.target.width(), context.target.height(), Color::rgba(0, 0, 0, 0));
    Context inner { context.root, context.styles, plane, context.ids, context.budget, context.pictures, context.group_pixels, context.masks };
    inner.masks.push_back(&mask);
    State inside = state;
    inside.opacity = 1;
    inside.clip = nullptr;
    inside.depth = state.depth + 1;
    if (attribute(mask, "maskContentUnits") == "objectBoundingBox")
        inside.ctm = Matrix::scale(box_width, box_height).then(Matrix::translate(space.bbox.left, space.bbox.top)).then(state.ctm);
    if (inside.depth <= 16)
        render_children(inner, inside, mask);
    context.budget = inner.budget;
    context.group_pixels = inner.group_pixels;
    paint::PlacedLayer const ink = ink_of(plane);
    bool const by_alpha = trimmed(attribute(mask, "mask-type")) == "alpha";
    paint::PixelRect const shown = device_rect(state.ctm, x, y, width, height).intersected(ink.rect());
    for (int row = shown.top; row < shown.bottom; ++row) {
        for (int column = shown.left; column < shown.right; ++column) {
            float const* const p = ink.at(column, row);
            coverage[static_cast<std::size_t>(row) * static_cast<std::size_t>(context.target.width()) + static_cast<std::size_t>(column)]
                = by_alpha ? p[3] : 0.2125f * p[0] + 0.7154f * p[1] + 0.0721f * p[2];
        }
    }
    return true;
}

// An element that is filtered, masked, blended or faded as one: drawn on a
// plane of its own, taken through its filter, then its clip, its mask and
// its opacity (filter-effects-1 §4), and laid over the picture.
void draw_apart(Context& context, State& state, dom::Element const& element, css::ComputedStyle const& style, dom::Element const* mask)
{
    // A shape with nothing to draw is not rendered, whatever its filter
    // would make of nothing.
    if (std::optional<Path> const path = shape_path(state, element, &style); path && path->empty())
        return;
    if (element.is_svg("image")
        && (length_attribute(element, "width", state.viewport_width, style.font_size, -1, &style) == 0
            || length_attribute(element, "height", state.viewport_height, style.font_size, -1, &style) == 0))
        return;
    StyleOf const styles = [&context](dom::Element const& of) { return style_of(context, of); };
    paint::PixelRect const whole { 0, 0, context.target.width(), context.target.height() };
    paint::FilterGraph graph;
    Overhang over;
    if (style.filter) {
        FilterSpace space { local_bbox(element, state.viewport_width, state.viewport_height, styles, 0), state.ctm, state.viewport_width, state.viewport_height };
        std::optional<paint::FilterGraph> made
            = graph_of(*style.filter, style.color, space, styles, [&context](std::string const& id) { return element_by_id(context, id); });
        if (!made)
            return;
        graph = std::move(*made);
        // Room for what the filter reads from past the picture's edges.
        paint::PixelRect const read = paint::source_needed(graph, whole);
        if (!read.empty()) {
            auto const room = [](int past) { return std::clamp(past, 0, 1024); };
            over = Overhang { room(-read.left), room(-read.top), room(read.right - whole.right), room(read.bottom - whole.bottom) };
        }
    }
    Bitmap plane(whole.right + over.left + over.right, whole.bottom + over.top + over.bottom, Color::rgba(0, 0, 0, 0));
    context.group_pixels -= static_cast<std::int64_t>(plane.width()) * plane.height();
    Context inner { context.root, context.styles, plane, context.ids, context.budget, context.pictures, context.group_pixels, context.masks };
    State inside = state;
    inside.opacity = 1;
    inside.clip = nullptr;
    if (over.any())
        inside.ctm = state.ctm.then(Matrix::translate(static_cast<float>(over.left), static_cast<float>(over.top)));
    draw_element(inner, inside, element, style, false);
    context.budget = inner.budget;
    context.group_pixels = inner.group_pixels;
    paint::PlacedLayer layer = ink_of(plane);
    layer.left -= over.left;
    layer.top -= over.top;
    if (!graph.empty())
        layer = paint::apply_graph(graph, std::move(layer), whole);
    if (layer.empty())
        return;
    std::shared_ptr<Mask const> const clip = clip_for(context, state, element, local_bbox(element, state.viewport_width, state.viewport_height, styles, 0));
    std::vector<float> coverage;
    if (mask && !mask_of(context, state, element, *mask, coverage))
        coverage.clear();
    std::optional<canvas::Composite> blend;
    if (style.mix_blend != css::BlendMode::Normal)
        blend = style.mix_blend == css::BlendMode::PlusLighter ? canvas::Composite::Lighter
                                                              : canvas::composite_by_name(css::blend_mode_keywords[static_cast<std::size_t>(style.mix_blend)]);
    paint::PixelRect const drawn = layer.rect().intersected(whole);
    for (int y = drawn.top; y < drawn.bottom; ++y) {
        for (int x = drawn.left; x < drawn.right; ++x) {
            float const* const p = layer.at(x, y);
            if (p[3] <= 0)
                continue;
            float keep = state.opacity;
            if (clip)
                keep *= static_cast<float>(clip->at(x, y)) / 255.0f;
            if (!coverage.empty())
                keep *= coverage[static_cast<std::size_t>(y) * static_cast<std::size_t>(whole.right) + static_cast<std::size_t>(x)];
            float const kept[4] = { p[0] * keep, p[1] * keep, p[2] * keep, p[3] * keep };
            Color const color = canvas::stored_color(kept);
            if (color.a == 0)
                continue;
            if (blend)
                context.target.set_pixel(x, y, canvas::composite_colors(*blend, color, context.target.pixel(x, y)));
            else
                context.target.blend_pixel(x, y, color);
        }
    }
}

// Whether an element's parts can overlap, so that fading each of them is
// not fading the whole.
bool draws_several(dom::Element const& element, css::ComputedStyle const& style)
{
    std::string const& name = element.local_name();
    if (name == "g" || name == "a" || name == "svg" || name == "switch") {
        int elements = 0;
        for (dom::Node const* const child : element.children())
            elements += child->is_element() ? 1 : 0;
        return elements > 1;
    }
    if (name == "use" || name == "text")
        return true;
    return name != "image" && style.fill.kind != css::SvgPaint::Kind::None && style.stroke.kind != css::SvgPaint::Kind::None;
}

void render_element(Context& context, State state, dom::Element const& element)
{
    if (element.namespace_uri() != dom::ns::svg)
        return;
    css::ComputedStyle const* const style = style_of(context, element);
    if (!style || style->display == css::Display::None || !conditions_pass(element))
        return;
    std::string const& name = element.local_name();
    // Never rendered directly: the definitions, the paint servers, the
    // clip paths, the descriptive elements.
    if (name == "defs" || name == "symbol" || name == "clipPath" || name == "mask" || name == "marker"
        || name == "pattern" || name == "linearGradient" || name == "radialGradient" || name == "title"
        || name == "desc" || name == "metadata" || name == "style" || name == "script"
        || name == "foreignObject" || name == "filter")
        return;
    state.ctm = element_transform(context, state, element, style).then(state.ctm);
    state.opacity *= std::clamp(style->opacity, 0.0f, 1.0f);
    if (state.opacity <= 0)
        return;
    std::int64_t const area = static_cast<std::int64_t>(context.target.width()) * context.target.height();
    if (context.group_pixels >= area) {
        dom::Element const* mask = nullptr;
        if (std::string const id = reference_of(attribute(element, "mask")); !id.empty()) {
            dom::Element const* const named = element_by_id(context, id);
            mask = named && named->is_svg("mask") ? named : nullptr;
        }
        if (style->filter || mask || style->mix_blend != css::BlendMode::Normal || (state.opacity < 1 && style->opacity < 1 && draws_several(element, *style))) {
            draw_apart(context, state, element, *style, mask);
            return;
        }
    }
    draw_element(context, state, element, *style, true);
}

// The element itself, its transform and opacity already in the state, cut
// by its own clip when `own_clip` is set.
void draw_element(Context& context, State& state, dom::Element const& element, css::ComputedStyle const& style, bool own_clip)
{
    std::string const& name = element.local_name();
    auto const clip_to = [&](std::optional<Box> const& bbox) {
        if (own_clip)
            state.clip = clip_for(context, state, element, bbox);
    };
    if (name == "svg") {
        float const em = style.font_size;
        float const x = length_attribute(element, "x", state.viewport_width, em, 0, &style);
        float const y = length_attribute(element, "y", state.viewport_height, em, 0, &style);
        float const width = length_attribute(element, "width", state.viewport_width, em, state.viewport_width, &style);
        float const height = length_attribute(element, "height", state.viewport_height, em, state.viewport_height, &style);
        clip_to(std::nullopt);
        render_viewport(context, state, element, style, x, y, width, height);
        return;
    }
    if (name == "switch") {
        // The first child that passes its conditions, and no other.
        clip_to(std::nullopt);
        if (dom::Element const* const chosen = switch_choice(element)) {
            State inner = state;
            inner.depth = state.depth + 1;
            render_element(context, inner, *chosen);
        }
        return;
    }
    if (name == "g" || name == "a") {
        clip_to(std::nullopt);
        render_children(context, state, element);
        return;
    }
    if (name == "use") {
        clip_to(std::nullopt);
        render_use(context, state, element, style);
        return;
    }
    if (name == "text") {
        clip_to(std::nullopt);
        Point pen;
        bool pen_set = false;
        render_text_element(context, state, element, style, pen, pen_set);
        return;
    }
    if (name == "image") {
        clip_to(std::nullopt);
        render_image(context, state, element, style);
        return;
    }
    if (std::optional<Path> path = shape_path(state, element, &style)) {
        if (path->empty())
            return;
        clip_to(bbox_of(*path));
        // Markers go on the vertices of a path, a line, a polyline and a
        // polygon (§13.8.2), not on the other shapes.
        draw_path(context, state, style, *path, name == "path" || name == "line" || name == "polyline" || name == "polygon");
        return;
    }
    // An element this subset does not know: what it holds may still be
    // shapes (an unknown container), so they are drawn.
    render_children(context, state, element);
}

dom::Element const* find_svg_root(dom::Node const& node)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_svg("svg"))
            return &element;
    }
    for (dom::Node const* child : node.children()) {
        if (dom::Element const* found = find_svg_root(*child))
            return found;
    }
    return nullptr;
}

} // namespace

std::optional<paint::FilterGraph> filter_graph(css::FilterList const& filters, Color current, FilterPlace const& place, dom::Document const* document,
    StyleOf const& style_of)
{
    FilterSpace const space { place.bounds, place.to_pixels, place.viewport_width, place.viewport_height };
    return graph_of(filters, current, space, style_of, [document](std::string const& id) -> dom::Element const* {
        if (!document)
            return nullptr;
        auto const& ids = document_ids(*document);
        auto const found = ids.find(id);
        return found == ids.end() ? nullptr : found->second;
    });
}

IntrinsicSize intrinsic_size(dom::Element const& svg)
{
    IntrinsicSize size;
    auto const absolute = [&](std::string_view name) -> std::optional<float> {
        std::string_view const text = trimmed(attribute(svg, name));
        if (text.empty() || text.ends_with('%') || text == "auto")
            return std::nullopt;
        std::optional<float> const value = parse_length(text, 0, 16);
        if (!value || !(*value >= 0))
            return std::nullopt;
        return value;
    };
    size.width = absolute("width");
    size.height = absolute("height");
    if (std::optional<ViewBox> const box = parse_view_box(attribute(svg, "viewBox")))
        size.ratio = box->width / box->height;
    else if (size.width && size.height && *size.height > 0)
        size.ratio = *size.width / *size.height;
    return size;
}

namespace {

// render() with the picture drawn `zoom_x` and `zoom_y` times its size in
// CSS px: the bitmap is width * zoom_x by height * zoom_y, and content
// without a viewBox to fit it is scaled by as much.
Bitmap render_zoomed(dom::Element const& svg, css::StyleMap const& styles, float width, float height,
    Pictures const* pictures, float zoom_x, float zoom_y, dom::Element const* view = nullptr, Overhang const& over = {});

}

Bitmap render(dom::Element const& svg, css::StyleMap const& styles, float width, float height, Pictures const* pictures, Overhang const& over)
{
    return render_zoomed(svg, styles, width, height, pictures, 1, 1, nullptr, over);
}

namespace {

// A <view> element (SVG 2 §8.3), when a picture's URL names one, takes the
// place of the root's viewBox and preserveAspectRatio.
// The zoom and pan a script gave an <svg> (currentScale, then
// currentTranslate), which come after the viewBox's fit; `device_x` and
// `device_y` are how many pixels of the picture one CSS pixel is. They move
// only an SVG document's own root: an <svg> inside an HTML page keeps the
// numbers and is drawn as it was.
Matrix zoom_and_pan(dom::Element const& root, float device_x = 1, float device_y = 1)
{
    auto const& all = root.document().svg_zoom_and_pan;
    if (all.empty() || root.parent() == nullptr || root.parent()->is_element())
        return Matrix {};
    auto const found = all.find(&root);
    if (found == all.end())
        return Matrix {};
    float const scale = static_cast<float>(found->second.scale);
    return Matrix::scale(scale, scale)
        .then(Matrix::translate(static_cast<float>(found->second.x) * device_x, static_cast<float>(found->second.y) * device_y));
}

Bitmap render_zoomed(dom::Element const& svg, css::StyleMap const& styles, float css_width, float css_height,
    Pictures const* pictures, float zoom_x, float zoom_y, dom::Element const* view, Overhang const& over)
{
    float const width = css_width * zoom_x;
    float const height = css_height * zoom_y;
    if (!std::isfinite(width) || !std::isfinite(height))
        return Bitmap(1, 1, Color::rgba(0, 0, 0, 0));
    int const w = std::max(1, static_cast<int>(std::lround(std::min(width, 1.0e5f))));
    int const h = std::max(1, static_cast<int>(std::lround(std::min(height, 1.0e5f))));
    Bitmap target(w + over.left + over.right, h + over.top + over.bottom, Color::rgba(0, 0, 0, 0));
    if (!svg.is_svg("svg"))
        return target;
    Context context { svg, styles, target, {}, 200000, pictures, std::int64_t { 1 } << 29, {} };
    collect_ids(context, svg);
    css::ComputedStyle const* const style = style_of(context, svg);
    if (!style || style->display == css::Display::None || view_box_disables(attribute(svg, "viewBox")))
        return target;
    State state;
    dom::Element const& framing = view && parse_view_box(attribute(*view, "viewBox")) ? *view : svg;
    std::optional<ViewBox> const box = parse_view_box(attribute(framing, "viewBox"));
    AspectRatio const ratio = parse_aspect_ratio(attribute(framing, "preserveAspectRatio"));
    state.ctm = (box ? view_box_transform(box, ratio, 0, 0, width, height) : Matrix::scale(zoom_x, zoom_y)).then(zoom_and_pan(svg, zoom_x, zoom_y))
                    .then(Matrix::translate(static_cast<float>(over.left), static_cast<float>(over.top)));
    state.viewport_width = box ? box->width : css_width;
    state.viewport_height = box ? box->height : css_height;
    state.opacity = 1; // the element's own opacity is the box's, painted by the page
    render_children(context, state, svg);
    return target;
}

}

bool looks_like_svg(std::vector<std::uint8_t> const& bytes)
{
    std::string_view text(reinterpret_cast<char const*>(bytes.data()), std::min<std::size_t>(bytes.size(), 4096));
    if (text.starts_with("\xEF\xBB\xBF"))
        text.remove_prefix(3);
    while (!text.empty() && is_space(text.front()))
        text.remove_prefix(1);
    if (!text.starts_with('<'))
        return false;
    // The root element must be svg: the first tag that is not a
    // declaration, a comment or a processing instruction.
    std::size_t pos = 0;
    while (pos < text.size()) {
        pos = text.find('<', pos);
        if (pos == std::string_view::npos)
            return false;
        std::string_view const rest = text.substr(pos);
        if (rest.starts_with("<?") || rest.starts_with("<!")) {
            std::size_t const end = rest.starts_with("<!--") ? text.find("-->", pos) : text.find('>', pos);
            if (end == std::string_view::npos)
                return false;
            pos = end + 1;
            continue;
        }
        if (rest.size() >= 4 && rest.starts_with("<svg")
            && (rest.size() == 4 || is_space(rest[4]) || rest[4] == '>' || rest[4] == '/' || rest[4] == ':'))
            return true;
        // A namespace prefix: <s:svg.
        std::size_t const colon = rest.find(':');
        std::size_t const space = rest.find_first_of(" \t\n\r>/");
        if (colon != std::string_view::npos && space != std::string_view::npos && colon < space
            && rest.substr(colon + 1, space - colon - 1) == "svg")
            return true;
        return false;
    }
    return false;
}

namespace {

// A decoded SVG document kept to draw its picture again at the size it is
// shown, the last few sizes kept.
// An SVG document shown as a picture paints its root element's background
// color under everything in it, as a document's canvas does (css-backgrounds
// on the root element); an inline <svg> in a page is a box the page's
// painter gives its background, so only a picture decoded whole takes it.
Bitmap over_root_background(Bitmap picture, dom::Element const& root, css::StyleMap const& styles)
{
    auto const found = styles.find(&root);
    if (found == styles.end() || found->second.background_color.a == 0)
        return picture;
    Bitmap under(picture.width(), picture.height(), found->second.background_color);
    under.draw(picture, 0, 0);
    under.natural = picture.natural;
    return under;
}

class SvgVector final : public VectorSource {
public:
    SvgVector(std::shared_ptr<dom::Document const> document, css::StyleMap styles, dom::Element const& root,
        dom::Element const* view, float width, float height)
        : m_document(std::move(document))
        , m_styles(std::move(styles))
        , m_root(root)
        , m_view(view)
        , m_width(width)
        , m_height(height)
    {
    }

    std::shared_ptr<Bitmap const> at(int width, int height) const override { return in_box(m_width, m_height, width, height); }

    std::shared_ptr<Bitmap const> in_box(float box_width, float box_height, int width, int height) const override
    {
        if (!(box_width > 0) || !(box_height > 0))
            return nullptr;
        if (width <= 0 || height <= 0 || static_cast<long long>(width) * height > 16LL * 1024 * 1024)
            return nullptr;
        std::lock_guard const lock(m_mutex);
        for (Drawn const& drawn : m_drawn) {
            if (drawn.width == width && drawn.height == height && drawn.box_width == box_width && drawn.box_height == box_height)
                return drawn.picture;
        }
        auto picture = std::make_shared<Bitmap const>(over_root_background(render_zoomed(m_root, m_styles, box_width, box_height,
            nullptr, static_cast<float>(width) / box_width, static_cast<float>(height) / box_height, m_view), m_root, m_styles));
        if (m_drawn.size() >= 4)
            m_drawn.erase(m_drawn.begin());
        m_drawn.push_back({ box_width, box_height, width, height, picture });
        return picture;
    }

private:
    std::shared_ptr<dom::Document const> m_document;
    css::StyleMap m_styles;
    dom::Element const& m_root;
    dom::Element const* m_view;
    float m_width;
    float m_height;
    mutable std::mutex m_mutex;
    struct Drawn {
        float box_width;
        float box_height;
        int width;
        int height;
        std::shared_ptr<Bitmap const> picture;
    };
    mutable std::vector<Drawn> m_drawn;
};

// The <view> element whose id a picture's URL names (SVG 2 §8.3), if any.
dom::Element const* view_named(dom::Node const& node, std::string_view id)
{
    if (node.is_element()) {
        auto const& element = static_cast<dom::Element const&>(node);
        if (element.is_svg("view") && attribute(element, "id") == id)
            return &element;
    }
    for (dom::Node const* child : node.children()) {
        if (dom::Element const* found = view_named(*child, id))
            return found;
    }
    return nullptr;
}

}

std::optional<Bitmap> decode_svg(std::vector<std::uint8_t> const& bytes, std::size_t max_pixels, float* scale,
    std::string_view fragment)
{
    if (scale)
        *scale = 1;
    if (!looks_like_svg(bytes))
        return std::nullopt;
    std::shared_ptr<dom::Document const> const document = html::parse_document_bytes(
        std::string_view(reinterpret_cast<char const*>(bytes.data()), bytes.size()));
    if (!document)
        return std::nullopt;
    dom::Element const* const root = find_svg_root(*document);
    if (!root || view_box_disables(attribute(*root, "viewBox")))
        return std::nullopt;
    css::StyleMap styles = css::resolve_styles(*document);
    IntrinsicSize size = intrinsic_size(*root);
    dom::Element const* const view = fragment.empty() ? nullptr : view_named(*document, fragment);
    std::optional<ViewBox> box = parse_view_box(attribute(*root, "viewBox"));
    if (view) {
        // The view's viewBox gives the picture its ratio in the root's place.
        if (std::optional<ViewBox> const framed = parse_view_box(attribute(*view, "viewBox"))) {
            box = framed;
            size.ratio = framed->width / framed->height;
        }
    }
    float width = 300;
    float height = 150;
    if (size.width && size.height) {
        width = *size.width;
        height = *size.height;
    } else if (size.width && size.ratio) {
        width = *size.width;
        height = width / *size.ratio;
    } else if (size.height && size.ratio) {
        height = *size.height;
        width = height * *size.ratio;
    } else if (box) {
        width = box->width;
        height = box->height;
    } else if (size.width) {
        width = *size.width;
    } else if (size.height) {
        height = *size.height;
    }
    if (!(width >= 1) || !(height >= 1))
        return std::nullopt;
    if (static_cast<double>(width) * static_cast<double>(height) > static_cast<double>(max_pixels))
        return std::nullopt;
    float factor = 1;
    if (scale) {
        float const shorter = std::min(width, height);
        factor = std::clamp(std::ceil(128.0f / shorter), 1.0f, 4.0f);
        while (factor > 1
            && static_cast<double>(width * factor) * static_cast<double>(height * factor) > static_cast<double>(max_pixels))
            factor -= 1;
        *scale = factor;
    }
    Bitmap picture = over_root_background(render_zoomed(*root, styles, width, height, nullptr, factor, factor, view), *root, styles);
    // A size of its own is a width or a height it writes, or one that its
    // ratio gives from the other (SVG 2 §8.2); with neither, the viewBox's
    // ratio is all it has, and without a viewBox not even that.
    picture.natural.width = size.width.has_value() || (size.height && size.ratio);
    picture.natural.height = size.height.has_value() || (size.width && size.ratio);
    picture.natural.ratio = (picture.natural.width && picture.natural.height) || size.ratio.has_value();
    picture.natural.density = factor;
    picture.natural.vector = std::make_shared<SvgVector const>(document, std::move(styles), *root, view, width, height);
    return picture;
}

// --- Geometry for script --------------------------------------------------------

namespace {

// The elements the walk never draws (render_element's list): they have no
// box of their own and add nothing to a container's.
bool never_rendered(std::string const& name)
{
    return name == "defs" || name == "symbol" || name == "clipPath" || name == "mask" || name == "marker" || name == "pattern"
        || name == "linearGradient" || name == "radialGradient" || name == "title" || name == "desc" || name == "metadata"
        || name == "style" || name == "script" || name == "filter" || name == "stop" || name == "animate" || name == "set"
        || name == "animateTransform" || name == "animateMotion" || name == "mpath";
}

bool displayed(dom::Element const& element, StyleOf const& style_of)
{
    css::ComputedStyle const* const style = style_of ? style_of(element) : nullptr;
    if (style && style->display == css::Display::None)
        return false;
    if (!conditions_pass(element))
        return false;
    // A <switch> shows one child.
    dom::Node const* const parent = element.parent();
    if (parent && parent->is_element() && static_cast<dom::Element const&>(*parent).is_svg("switch"))
        return switch_choice(static_cast<dom::Element const&>(*parent)) == &element;
    return true;
}

float em_for(dom::Element const& element, StyleOf const& style_of)
{
    return em_of(style_of ? style_of(element) : nullptr);
}

// A nested <svg>'s viewport within its parent: its rectangle and the
// matrix that fits its viewBox into it; `viewport` becomes the one inside.
Matrix nested_viewport(dom::Element const& element, float em, float& viewport_width, float& viewport_height,
    css::ComputedStyle const* style)
{
    float const x = length_attribute(element, "x", viewport_width, em, 0, style);
    float const y = length_attribute(element, "y", viewport_height, em, 0, style);
    float const width = length_attribute(element, "width", viewport_width, em, viewport_width, style);
    float const height = length_attribute(element, "height", viewport_height, em, viewport_height, style);
    std::optional<ViewBox> const box = parse_view_box(attribute(element, "viewBox"));
    viewport_width = box ? box->width : width;
    viewport_height = box ? box->height : height;
    return view_box_transform(box, parse_aspect_ratio(attribute(element, "preserveAspectRatio")), x, y, width, height);
}

// From a child's user space to its parent's: its transform, and for a
// nested <svg> its viewport inside that; the viewport sizes move with it.
Matrix local_transform(dom::Element const& child, float em, float& viewport_width, float& viewport_height, StyleOf const& style_of)
{
    Matrix const own
        = element_transform(child, style_of ? style_of(child) : nullptr, viewport_width, viewport_height, style_of);
    if (child.is_svg("svg"))
        return nested_viewport(child, em, viewport_width, viewport_height, style_of ? style_of(child) : nullptr).then(own);
    return own;
}

Box union_of(std::optional<Box> const& a, Box const& b)
{
    if (!a)
        return b;
    return Box { std::min(a->left, b.left), std::min(a->top, b.top), std::max(a->right, b.right), std::max(a->bottom, b.bottom) };
}

Box mapped(Box const& box, Matrix const& matrix)
{
    Point const corners[4] = { matrix.apply(Point { box.left, box.top }), matrix.apply(Point { box.right, box.top }),
        matrix.apply(Point { box.left, box.bottom }), matrix.apply(Point { box.right, box.bottom }) };
    Box out { corners[0].x, corners[0].y, corners[0].x, corners[0].y };
    for (Point const& p : corners)
        out = union_of(out, Box { p.x, p.y, p.x, p.y });
    return out;
}

// The font a text element is drawn in, and its advance over everything it
// holds, tspans included.
text::FontStack const& text_fonts(css::ComputedStyle const& style)
{
    text::FontRequest request;
    if (style.font_family)
        request.families = *style.font_family;
    request.weight = style.font_weight;
    request.italic = style.font_style != css::FontStyle::Normal;
    return text::FontManager::instance().resolve(request);
}

float advance_of(dom::Element const& element, StyleOf const& style_of)
{
    css::ComputedStyle const* const style = style_of ? style_of(element) : nullptr;
    if (!style || style->display == css::Display::None)
        return 0;
    float width = 0;
    for (dom::Node const* child : element.children()) {
        if (child->is_element()) {
            auto const& span = static_cast<dom::Element const&>(*child);
            if (span.is_svg("tspan") || span.is_svg("textPath") || span.is_svg("a"))
                width += advance_of(span, style_of);
        } else if (child->is_text()) {
            std::u32string const text = collapsed_text(static_cast<dom::Text const&>(*child).data);
            if (!text.empty() && style->font_size > 0 && std::isfinite(style->font_size))
                width += text_fonts(*style).measure(text, style->font_size);
        }
    }
    return width;
}

// A text element's box: from its anchor along its advance, from the
// ascent above its baseline to the descent below.
Box text_box(dom::Element const& element, StyleOf const& style_of)
{
    css::ComputedStyle const* const style = style_of ? style_of(element) : nullptr;
    std::vector<float> const xs = parse_numbers(attribute(element, "x"));
    std::vector<float> const ys = parse_numbers(attribute(element, "y"));
    std::vector<float> const dxs = parse_numbers(attribute(element, "dx"));
    std::vector<float> const dys = parse_numbers(attribute(element, "dy"));
    float const x = (xs.empty() ? 0 : xs.front()) + (dxs.empty() ? 0 : dxs.front());
    float const y = (ys.empty() ? 0 : ys.front()) + (dys.empty() ? 0 : dys.front());
    float const width = advance_of(element, style_of);
    if (!style || width <= 0)
        return Box { x, y, x, y };
    std::string_view anchor = "start";
    for (dom::Node const* node = &element; node && node->is_element(); node = node->parent()) {
        std::string_view const written = trimmed(attribute(static_cast<dom::Element const&>(*node), "text-anchor"));
        if (!written.empty()) {
            anchor = written;
            break;
        }
    }
    float const left = anchor == "middle" ? x - width / 2 : anchor == "end" ? x - width : x;
    text::FaceMetrics const metrics = text_fonts(*style).primary().metrics(style->font_size);
    return Box { left, y - metrics.ascent, left + width, y + metrics.descent };
}

std::optional<Box> drawn_box(dom::Element const& element, float viewport_width, float viewport_height, StyleOf const& style_of,
    BoxOptions const& options, int depth);

// A container's box: the union of what its rendered children draw, each
// through its own transform; none when none of them draws anything.
std::optional<Box> children_box(dom::Element const& element, float viewport_width, float viewport_height, StyleOf const& style_of,
    BoxOptions const& options, int depth)
{
    std::optional<Box> total;
    for (dom::Node const* child : element.children()) {
        if (!child->is_element())
            continue;
        auto const& child_element = static_cast<dom::Element const&>(*child);
        if (child_element.namespace_uri() != dom::ns::svg || never_rendered(child_element.local_name()) || !displayed(child_element, style_of))
            continue;
        float inner_width = viewport_width;
        float inner_height = viewport_height;
        Matrix const local = local_transform(child_element, em_for(child_element, style_of), inner_width, inner_height, style_of);
        // What draws nothing (a rect of no width, a path of no segments,
        // an empty group) adds nothing, not even a point.
        if (std::optional<Box> const box = drawn_box(child_element, inner_width, inner_height, style_of, options, depth + 1))
            total = union_of(total, mapped(*box, local));
    }
    return total;
}

// A shape's box from its outline: the geometry, and with `stroke` what its
// stroke covers. A moveto that draws nothing counts only when the path is
// nothing else, and then the last of them.
std::optional<Box> shape_box(Path const& path, State const& state, css::ComputedStyle const* style, BoxOptions const& options)
{
    std::vector<Polyline> const lines = flatten(path, 0.01f);
    std::optional<Box> box;
    if (options.fill) {
        std::optional<Point> alone;
        for (Polyline const& line : lines) {
            if (line.points.size() == 1 && !line.closed) {
                alone = line.points.front();
                continue;
            }
            for (Point const& p : line.points)
                box = union_of(box, Box { p.x, p.y, p.x, p.y });
        }
        if (!box && alone)
            box = Box { alone->x, alone->y, alone->x, alone->y };
    }
    if (options.stroke && style && style->stroke.kind != css::SvgPaint::Kind::None) {
        StrokeStyle const stroke_style = stroke_style_of(state, *style);
        // (A moveto that draws nothing has no stroke, whatever the cap.)
        std::vector<Polyline> stroked;
        for (Polyline const& line : lines) {
            if (line.points.size() > 1 || line.closed)
                stroked.push_back(line);
        }
        if (stroke_style.width > 0 && !stroked.empty()) {
            if (std::optional<Box> const outline = bounds_of(stroke(stroked, stroke_style)))
                box = union_of(box, *outline);
        }
    }
    return box;
}

// The element an id names, in the tree the element is in (which need not
// be a document's).
dom::Element const* in_tree_by_id(dom::Element const& from, std::string const& id)
{
    if (id.empty())
        return nullptr;
    dom::Node const* top = &from;
    while (top->parent())
        top = top->parent();
    std::vector<dom::Node const*> pending { top };
    while (!pending.empty()) {
        dom::Node const* const node = pending.back();
        pending.pop_back();
        if (node->is_element() && attribute(static_cast<dom::Element const&>(*node), "id") == id)
            return static_cast<dom::Element const*>(node);
        std::vector<dom::Node*> const& children = node->children();
        for (auto child = children.rbegin(); child != children.rend(); ++child)
            pending.push_back(*child);
    }
    return nullptr;
}

// What of `box` the element's clip path lets through: the box met with
// the box of the clip path's own content (in the units clipPathUnits names,
// `reference` being the element's own geometry), and with what clips the
// clip path in turn. None when nothing is left.
std::optional<Box> clipped_box(dom::Element const& element, Box const& box, std::optional<Box> const& reference, float viewport_width,
    float viewport_height, StyleOf const& style_of, int depth)
{
    std::string const id = reference_of(attribute(element, "clip-path"));
    if (id.empty())
        return box;
    dom::Element const* const clip = in_tree_by_id(element, id);
    if (depth > 32 || !clip || !clip->is_svg("clipPath"))
        return std::nullopt;
    BoxOptions inside;
    inside.clipped = true;
    std::optional<Box> through = children_box(*clip, viewport_width, viewport_height, style_of, inside, depth + 1);
    if (!through)
        return std::nullopt;
    if (ascii_ci_equals(trimmed(attribute(*clip, "clipPathUnits")), "objectBoundingBox")) {
        if (!reference || reference->right - reference->left <= 0 || reference->bottom - reference->top <= 0)
            return std::nullopt;
        through = mapped(*through,
            Matrix::scale(reference->right - reference->left, reference->bottom - reference->top).then(Matrix::translate(reference->left, reference->top)));
    }
    through = mapped(*through, parse_transform(attribute(*clip, "transform")));
    through = clipped_box(*clip, *through, reference, viewport_width, viewport_height, style_of, depth + 1);
    if (!through)
        return std::nullopt;
    Box const met { std::max(box.left, through->left), std::max(box.top, through->top), std::min(box.right, through->right),
        std::min(box.bottom, through->bottom) };
    if (met.right < met.left || met.bottom < met.top)
        return std::nullopt;
    return met;
}

// What an element draws, in its own user space; none for what draws
// nothing: an element that is never rendered, a shape whose geometry is
// off, an image or a foreignObject of no size, a <use> of nothing, a
// container none of whose children draws.
std::optional<Box> drawn_box(dom::Element const& element, float viewport_width, float viewport_height, StyleOf const& style_of,
    BoxOptions const& options, int depth)
{
    if (depth > 32)
        return std::nullopt;
    std::string const& name = element.local_name();
    if (never_rendered(name))
        return std::nullopt;
    css::ComputedStyle const* const own = style_of ? style_of(element) : nullptr;
    float const em = em_for(element, style_of);
    State state;
    state.viewport_width = viewport_width;
    state.viewport_height = viewport_height;
    std::optional<Box> box; // what is drawn
    std::optional<Box> reference; // its geometry, which bounding-box units are of
    if (std::optional<Path> const path = shape_path(state, element, own)) {
        if (path->empty())
            return std::nullopt;
        reference = shape_box(*path, state, own, BoxOptions {});
        box = shape_box(*path, state, own, options);
    } else if (name == "text" || name == "tspan") {
        if (advance_of(element, style_of) <= 0)
            return std::nullopt;
        box = reference = text_box(element, style_of);
    } else if (name == "image" || name == "foreignObject") {
        float const x = length_attribute(element, "x", viewport_width, em, 0, own);
        float const y = length_attribute(element, "y", viewport_height, em, 0, own);
        float const width = length_attribute(element, "width", viewport_width, em, 0, own);
        float const height = length_attribute(element, "height", viewport_height, em, 0, own);
        if (width <= 0 || height <= 0)
            return std::nullopt;
        box = reference = Box { x, y, x + width, y + height };
    } else if (name == "use") {
        dom::Element const* const target = in_tree_by_id(element, reference_of(href_of(element)));
        if (!target || target == &element)
            return std::nullopt;
        float const x = length_attribute(element, "x", viewport_width, em);
        float const y = length_attribute(element, "y", viewport_height, em);
        std::optional<Box> inner = target->is_svg("symbol") ? children_box(*target, viewport_width, viewport_height, style_of, options, depth + 1)
                                                             : drawn_box(*target, viewport_width, viewport_height, style_of, options, depth + 1);
        if (!inner)
            return std::nullopt;
        if (!target->is_svg("symbol"))
            inner = mapped(*inner, parse_transform(attribute(*target, "transform")));
        box = reference = mapped(*inner, Matrix::translate(x, y));
    } else {
        box = reference = children_box(element, viewport_width, viewport_height, style_of, options, depth);
    }
    if (box && options.clipped)
        box = clipped_box(element, *box, reference, viewport_width, viewport_height, style_of, depth);
    return box;
}

// The same as a box that is all zeros for what draws nothing.
Box local_bbox(dom::Element const& element, float viewport_width, float viewport_height, StyleOf const& style_of, int depth)
{
    return drawn_box(element, viewport_width, viewport_height, style_of, BoxOptions {}, depth).value_or(Box {});
}

}

bool conditions_pass(dom::Element const& element)
{
    // (Read as written: an animation of these attributes changes nothing.)
    if (dom::Attr const* const extensions = element.find_attribute("requiredExtensions")) {
        // Every extension named has to be one that is understood here:
        // XHTML and MathML content. A list of none fails.
        bool any = false;
        std::string_view rest = extensions->value;
        while (!rest.empty()) {
            while (!rest.empty() && is_space(rest.front()))
                rest.remove_prefix(1);
            std::size_t end = 0;
            while (end < rest.size() && !is_space(rest[end]))
                ++end;
            if (end == 0)
                break;
            std::string_view const name = rest.substr(0, end);
            if (name != dom::ns::html && name != dom::ns::mathml)
                return false;
            any = true;
            rest.remove_prefix(end);
        }
        if (!any)
            return false;
    }
    if (dom::Attr const* const languages = element.find_attribute("systemLanguage")) {
        // One of the languages listed has to be the user's: the same tag,
        // one that goes on from it after a hyphen (BCP 47's basic
        // filtering: "en-US-x" for "en-US"), or the language alone that the
        // user's tag begins with ("en" for "en-US", as SVG 1.1 had it and a
        // user who reads en-US reads).
        constexpr std::string_view user = "en-US";
        auto const same = [](std::string_view a, std::string_view b) {
            return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
                auto const lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; };
                return lower(x) == lower(y);
            });
        };
        bool matched = false;
        std::string_view rest = languages->value;
        while (!matched) {
            std::size_t const comma = rest.find(',');
            std::string_view tag = rest.substr(0, comma);
            while (!tag.empty() && is_space(tag.front()))
                tag.remove_prefix(1);
            while (!tag.empty() && is_space(tag.back()))
                tag.remove_suffix(1);
            if (!tag.empty()
                && (same(tag, user) || (tag.size() < user.size() && user[tag.size()] == '-' && same(tag, user.substr(0, tag.size())))
                    || (tag.size() > user.size() && tag[user.size()] == '-' && same(tag.substr(0, user.size()), user))))
                matched = true;
            if (comma == std::string_view::npos)
                break;
            rest.remove_prefix(comma + 1);
        }
        if (!matched)
            return false;
    }
    return true;
}

dom::Element const* switch_choice(dom::Element const& switch_element)
{
    for (dom::Node const* child : switch_element.children()) {
        if (!child->is_element())
            continue;
        auto const& element = static_cast<dom::Element const&>(*child);
        if (element.namespace_uri() == dom::ns::svg && conditions_pass(element))
            return &element;
    }
    return nullptr;
}

dom::Element const* outermost_svg(dom::Element const& element)
{
    dom::Element const* found = element.is_svg("svg") ? &element : nullptr;
    for (dom::Node const* node = element.parent(); node && node->is_element(); node = node->parent()) {
        auto const& ancestor = static_cast<dom::Element const&>(*node);
        if (ancestor.namespace_uri() != dom::ns::svg)
            break;
        if (ancestor.is_svg("svg"))
            found = &ancestor;
    }
    return found;
}

std::optional<UserSpace> user_space(dom::Element const& root, dom::Element const& element, float width, float height, StyleOf const& style_of)
{
    std::vector<dom::Element const*> chain;
    for (dom::Node const* node = &element; node; node = node->parent()) {
        if (!node->is_element())
            return std::nullopt;
        auto const& at = static_cast<dom::Element const&>(*node);
        if (!displayed(at, style_of))
            return std::nullopt;
        chain.push_back(&at);
        if (&at == &root)
            break;
    }
    if (chain.empty() || chain.back() != &root)
        return std::nullopt;
    UserSpace space;
    std::optional<ViewBox> const box = parse_view_box(attribute(root, "viewBox"));
    space.ctm = view_box_transform(box, parse_aspect_ratio(attribute(root, "preserveAspectRatio")), 0, 0, width, height).then(zoom_and_pan(root));
    space.viewport_width = box ? box->width : width;
    space.viewport_height = box ? box->height : height;
    for (std::size_t i = chain.size() - 1; i-- > 0;) {
        dom::Element const& at = *chain[i];
        space.ctm = local_transform(at, em_for(at, style_of), space.viewport_width, space.viewport_height, style_of).then(space.ctm);
    }
    return space;
}

std::optional<Path> geometry_of(dom::Element const& element, UserSpace const& space, StyleOf const& style_of)
{
    State state;
    state.viewport_width = space.viewport_width;
    state.viewport_height = space.viewport_height;
    return shape_path(state, element, style_of ? style_of(element) : nullptr);
}

Box bounding_box(dom::Element const& element, UserSpace const& space, StyleOf const& style_of, BoxOptions const& options)
{
    return drawn_box(element, space.viewport_width, space.viewport_height, style_of, options, 0).value_or(Box {});
}

bool in_never_rendered(dom::Element const& element)
{
    for (dom::Node const* node = &element; node && node->is_element(); node = node->parent()) {
        auto const& at = static_cast<dom::Element const&>(*node);
        if (at.namespace_uri() == dom::ns::svg && never_rendered(at.local_name()))
            return true;
    }
    return false;
}

float path_length(Path const& path)
{
    float total = 0;
    for (Polyline const& line : flatten(path, 0.001f)) {
        for (std::size_t i = 1; i < line.points.size(); ++i)
            total += std::hypot(line.points[i].x - line.points[i - 1].x, line.points[i].y - line.points[i - 1].y);
        if (line.closed && line.points.size() > 1)
            total += std::hypot(line.points.front().x - line.points.back().x, line.points.front().y - line.points.back().y);
    }
    return total;
}

Point point_at_length(Path const& path, float distance)
{
    std::vector<Polyline> const lines = flatten(path, 0.001f);
    Point last;
    bool any = false;
    float remaining = std::max(0.0f, distance);
    for (Polyline const& line : lines) {
        std::vector<Point> points = line.points;
        if (line.closed && points.size() > 1)
            points.push_back(points.front());
        if (points.empty())
            continue;
        if (!any) {
            last = points.front();
            any = true;
        }
        for (std::size_t i = 1; i < points.size(); ++i) {
            float const step = std::hypot(points[i].x - points[i - 1].x, points[i].y - points[i - 1].y);
            if (step > 0 && remaining <= step) {
                float const t = remaining / step;
                return Point { points[i - 1].x + t * (points[i].x - points[i - 1].x), points[i - 1].y + t * (points[i].y - points[i - 1].y) };
            }
            remaining -= step;
            last = points[i];
        }
    }
    return last;
}

bool point_in_fill(Path const& path, Point point, bool even_odd)
{
    int winding = 0;
    int crossings = 0;
    for (Polyline const& line : flatten(path, 0.01f)) {
        std::size_t const count = line.points.size();
        for (std::size_t i = 0; i < count; ++i) {
            Point const a = line.points[i];
            Point const b = line.points[(i + 1) % count];
            if ((a.y <= point.y) != (b.y <= point.y)) {
                float const x = a.x + (point.y - a.y) / (b.y - a.y) * (b.x - a.x);
                if (x > point.x) {
                    winding += b.y > a.y ? 1 : -1;
                    ++crossings;
                }
            }
        }
    }
    return even_odd ? (crossings % 2) == 1 : winding != 0;
}

bool point_in_stroke(Path const& path, Point point, float stroke_width)
{
    float const reach = stroke_width / 2;
    for (Polyline const& line : flatten(path, 0.01f)) {
        std::vector<Point> points = line.points;
        if (line.closed && points.size() > 1)
            points.push_back(points.front());
        for (std::size_t i = 0; i + 1 < points.size() || (points.size() == 1 && i == 0); ++i) {
            Point const a = points[i];
            Point const b = points.size() == 1 ? a : points[i + 1];
            float const dx = b.x - a.x;
            float const dy = b.y - a.y;
            float const length_squared = dx * dx + dy * dy;
            float t = length_squared > 0 ? ((point.x - a.x) * dx + (point.y - a.y) * dy) / length_squared : 0;
            t = std::clamp(t, 0.0f, 1.0f);
            if (std::hypot(point.x - (a.x + t * dx), point.y - (a.y + t * dy)) <= reach)
                return true;
            if (points.size() == 1)
                break;
        }
    }
    return false;
}

float text_length(dom::Element const& element, StyleOf const& style_of)
{
    return advance_of(element, style_of);
}

namespace {

// One element's own hit (not its children's), the point in its user space.
bool hits_itself(dom::Element const& element, css::ComputedStyle const& style, float viewport_width, float viewport_height, Point point,
    StyleOf const& style_of)
{
    std::string const& name = element.local_name();
    if (name == "text") {
        Box const box = text_box(element, style_of);
        return point.x >= box.left && point.x <= box.right && point.y >= box.top && point.y <= box.bottom;
    }
    if (name == "image" || name == "foreignObject") {
        Box const box = local_bbox(element, viewport_width, viewport_height, style_of, 0);
        return point.x >= box.left && point.x <= box.right && point.y >= box.top && point.y <= box.bottom;
    }
    State state;
    state.viewport_width = viewport_width;
    state.viewport_height = viewport_height;
    std::optional<Path> const path = shape_path(state, element, &style);
    if (!path || path->empty())
        return false;
    if (style.fill.kind != css::SvgPaint::Kind::None && point_in_fill(*path, point, style.fill_rule == css::FillRule::EvenOdd))
        return true;
    if (style.stroke.kind != css::SvgPaint::Kind::None) {
        float width = 1;
        if (style.stroke_width.kind == css::LengthPercent::Kind::Px)
            width = style.stroke_width.value;
        else if (style.stroke_width.kind == css::LengthPercent::Kind::Percent)
            width = style.stroke_width.value / 100 * std::sqrt((viewport_width * viewport_width + viewport_height * viewport_height) / 2);
        if (point_in_stroke(*path, point, std::max(width, 1.0f)))
            return true;
    }
    return false;
}

// The children of a container, last first (the last drawn is on top); the
// point in the container's user space.
dom::Element const* hit_children(dom::Element const& container, float viewport_width, float viewport_height, Point point,
    StyleOf const& style_of, int depth);

dom::Element const* hit_element(dom::Element const& element, float viewport_width, float viewport_height, Point point, StyleOf const& style_of,
    int depth)
{
    if (depth > 32 || element.namespace_uri() != dom::ns::svg || never_rendered(element.local_name()))
        return nullptr;
    css::ComputedStyle const* const style = style_of ? style_of(element) : nullptr;
    if (!style || style->display == css::Display::None)
        return nullptr;
    // Into the element's own user space: its transform, and for a nested
    // <svg> its viewport.
    float inner_width = viewport_width;
    float inner_height = viewport_height;
    Matrix const local = local_transform(element, style->font_size, inner_width, inner_height, style_of);
    std::optional<Matrix> const inverse = local.inverse();
    if (!inverse)
        return nullptr;
    Point const inside = inverse->apply(point);
    std::string const& name = element.local_name();
    if (name == "svg" || name == "g" || name == "a" || name == "switch")
        return hit_children(element, inner_width, inner_height, inside, style_of, depth + 1);
    if (name == "use") {
        // What the use draws is hit as the use.
        std::string const id = reference_of(href_of(element));
        dom::Node const* top = &element;
        while (top->parent())
            top = top->parent();
        std::vector<dom::Node const*> pending { top };
        dom::Element const* target = nullptr;
        while (!pending.empty() && !id.empty() && !target) {
            dom::Node const* const node = pending.back();
            pending.pop_back();
            if (node->is_element() && attribute(static_cast<dom::Element const&>(*node), "id") == id)
                target = static_cast<dom::Element const*>(node);
            for (dom::Node const* child : node->children())
                pending.push_back(child);
        }
        if (!target || target == &element)
            return nullptr;
        float const em = style->font_size;
        Point const shifted { inside.x - length_attribute(element, "x", viewport_width, em), inside.y - length_attribute(element, "y", viewport_height, em) };
        bool const hit = target->is_svg("symbol") ? hit_children(*target, viewport_width, viewport_height, shifted, style_of, depth + 1) != nullptr
                                                  : hit_element(*target, viewport_width, viewport_height, shifted, style_of, depth + 1) != nullptr;
        return hit ? &element : nullptr;
    }
    if (!style->pointer_events || style->visibility == css::Visibility::Hidden)
        return name == "text" ? nullptr : hit_children(element, inner_width, inner_height, inside, style_of, depth + 1);
    if (hits_itself(element, *style, viewport_width, viewport_height, inside, style_of)) {
        // Inside a text, the tspan the point is over answers when it can be
        // told apart: here, the text itself.
        return &element;
    }
    // An element this subset does not know may hold shapes.
    if (name != "text" && name != "image" && name != "foreignObject" && !shape_path(State {}, element, style))
        return hit_children(element, inner_width, inner_height, inside, style_of, depth + 1);
    return nullptr;
}

dom::Element const* hit_children(dom::Element const& container, float viewport_width, float viewport_height, Point point,
    StyleOf const& style_of, int depth)
{
    std::vector<dom::Element const*> children;
    for (dom::Node const* child : container.children()) {
        if (child->is_element())
            children.push_back(static_cast<dom::Element const*>(child));
    }
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
        if (dom::Element const* const hit = hit_element(**it, viewport_width, viewport_height, point, style_of, depth))
            return hit;
    }
    return nullptr;
}

}

dom::Element const* element_at(dom::Element const& root, float width, float height, Point point, StyleOf const& style_of)
{
    if (!root.is_svg("svg"))
        return nullptr;
    std::optional<ViewBox> const box = parse_view_box(attribute(root, "viewBox"));
    Matrix const fit = view_box_transform(box, parse_aspect_ratio(attribute(root, "preserveAspectRatio")), 0, 0, width, height).then(zoom_and_pan(root));
    std::optional<Matrix> const inverse = fit.inverse();
    if (!inverse)
        return nullptr;
    return hit_children(root, box ? box->width : width, box ? box->height : height, inverse->apply(point), style_of, 0);
}

}
