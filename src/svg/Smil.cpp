#include "svg/Smil.h"

#include "svg/Svg.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <functional>

namespace sashfold::svg {

namespace {

using smil_time::earliest;
using smil_time::indefinite;
using smil_time::is_finite;
using smil_time::unresolved;

// No interval is longer than this many seconds, so that sums of times
// stay exact enough to compare.
constexpr double longest = 1e12;

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::string_view trim(std::string_view text)
{
    while (!text.empty() && is_space(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && is_space(text.back()))
        text.remove_suffix(1);
    return text;
}

std::vector<std::string_view> split(std::string_view text, char separator)
{
    std::vector<std::string_view> pieces;
    std::size_t start = 0;
    for (;;) {
        std::size_t const at = text.find(separator, start);
        if (at == std::string_view::npos) {
            pieces.push_back(text.substr(start));
            return pieces;
        }
        pieces.push_back(text.substr(start, at - start));
        start = at + 1;
    }
}

// A number as SVG writes one, from `at`; false when none starts there.
bool scan_number(std::string_view text, std::size_t& at, double& out)
{
    std::size_t i = at;
    if (i < text.size() && (text[i] == '+' || text[i] == '-'))
        ++i;
    std::size_t const digits_start = i;
    while (i < text.size() && is_digit(text[i]))
        ++i;
    if (i < text.size() && text[i] == '.') {
        std::size_t j = i + 1;
        while (j < text.size() && is_digit(text[j]))
            ++j;
        if (i == digits_start && j == i + 1)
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
    std::string const piece(text.substr(at, i - at));
    double const value = std::strtod(piece.c_str(), nullptr);
    if (!std::isfinite(value))
        return false;
    out = value;
    at = i;
    return true;
}

// The whole text as one number.
std::optional<double> whole_number(std::string_view text)
{
    text = trim(text);
    std::size_t at = 0;
    double value = 0;
    if (!scan_number(text, at, value) || at != text.size())
        return std::nullopt;
    return value;
}

std::optional<std::string_view> attribute_of(dom::Element const& element, std::string_view name)
{
    dom::Attr const* const found = element.find_attribute(name);
    if (!found)
        return std::nullopt;
    return std::string_view(found->value);
}

std::string text_of(dom::Element const& element, std::string_view name)
{
    dom::Attr const* const found = element.find_attribute(name);
    return found ? found->value : std::string();
}

// href, or the older xlink:href.
std::optional<std::string_view> href_of(dom::Element const& element)
{
    std::optional<std::string_view> older;
    for (dom::Attr const& attr : element.attributes()) {
        if (attr.local_name != "href")
            continue;
        if (attr.prefix.empty() && attr.namespace_uri.empty())
            return std::string_view(attr.value);
        older = std::string_view(attr.value);
    }
    return older;
}

std::string number_text(double value)
{
    if (!std::isfinite(value))
        return "0";
    double const rounded = std::round(value * 1e6) / 1e6;
    if (rounded == 0)
        return "0";
    std::string text = std::to_string(rounded);
    if (text.find('.') != std::string::npos) {
        while (text.back() == '0')
            text.pop_back();
        if (text.back() == '.')
            text.pop_back();
    }
    return text;
}

// A cubic Bézier timing curve from (0,0) to (1,1) through two control
// points: the y where the curve's x is `x`.
double spline_at(std::array<double, 4> const& spline, double x)
{
    auto const along = [](double a, double b, double t) {
        double const u = 1 - t;
        return 3 * u * u * t * a + 3 * u * t * t * b + t * t * t;
    };
    double low = 0;
    double high = 1;
    double t = x;
    for (int i = 0; i < 48; ++i) {
        double const at = along(spline[0], spline[2], t);
        if (std::abs(at - x) < 1e-9)
            break;
        if (at < x)
            low = t;
        else
            high = t;
        t = (low + high) / 2;
    }
    return along(spline[1], spline[3], t);
}

}

// --- Clock values ---------------------------------------------------------------

std::optional<double> parse_clock_value(std::string_view text)
{
    text = trim(text);
    if (text.empty())
        return std::nullopt;
    auto const digits = [](std::string_view piece) {
        return !piece.empty() && std::all_of(piece.begin(), piece.end(), is_digit);
    };
    auto const to_number = [](std::string_view piece) { return std::strtod(std::string(piece).c_str(), nullptr); };
    if (text.find(':') != std::string_view::npos) {
        // Hours:Minutes:Seconds or Minutes:Seconds, the seconds with a
        // fraction if any; minutes and seconds are two digits, 00 to 59.
        std::vector<std::string_view> const parts = split(text, ':');
        if (parts.size() != 2 && parts.size() != 3)
            return std::nullopt;
        std::string_view seconds = parts.back();
        std::string_view fraction;
        if (std::size_t const dot = seconds.find('.'); dot != std::string_view::npos) {
            fraction = seconds.substr(dot + 1);
            seconds = seconds.substr(0, dot);
            if (!digits(fraction))
                return std::nullopt;
        }
        std::string_view const minutes = parts[parts.size() - 2];
        if (seconds.size() != 2 || !digits(seconds) || minutes.size() != 2 || !digits(minutes))
            return std::nullopt;
        double const seconds_value = to_number(seconds);
        double const minutes_value = to_number(minutes);
        if (seconds_value > 59 || minutes_value > 59)
            return std::nullopt;
        double total = minutes_value * 60 + seconds_value;
        if (!fraction.empty())
            total += to_number(std::string("0.") + std::string(fraction));
        if (parts.size() == 3) {
            if (!digits(parts[0]))
                return std::nullopt;
            total += to_number(parts[0]) * 3600;
        }
        return total;
    }
    // A count with a metric: h, min, s (the default) or ms.
    std::size_t at = 0;
    while (at < text.size() && is_digit(text[at]))
        ++at;
    if (at == 0)
        return std::nullopt;
    if (at < text.size() && text[at] == '.') {
        std::size_t const start = ++at;
        while (at < text.size() && is_digit(text[at]))
            ++at;
        if (at == start)
            return std::nullopt;
    }
    double const count = to_number(text.substr(0, at));
    std::string_view const metric = text.substr(at);
    if (metric.empty() || metric == "s")
        return count;
    if (metric == "ms")
        return count / 1000;
    if (metric == "min")
        return count * 60;
    if (metric == "h")
        return count * 3600;
    return std::nullopt;
}

namespace {

// An offset: a clock value with a sign in front, spaces allowed around it.
std::optional<double> parse_offset(std::string_view text)
{
    text = trim(text);
    double sign = 1;
    if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
        sign = text.front() == '-' ? -1 : 1;
        text = trim(text.substr(1));
    }
    std::optional<double> const clock = parse_clock_value(text);
    if (!clock)
        return std::nullopt;
    return sign * *clock;
}

}

// --- The animation function -----------------------------------------------------

SmilSegment smil_segment(SmilFunction const& function, double percent, bool discrete, std::vector<double> const* distances,
    bool past_half)
{
    using Mode = SmilFunction::Mode;
    // A to- or a by-animation runs between what lies under it and its one
    // value: two values as far as its timing goes.
    std::size_t const count = function.mode == Mode::To || function.mode == Mode::By ? 2 : function.values.size();
    SmilSegment segment;
    if (count < 2)
        return segment;
    percent = std::clamp(percent, 0.0, 1.0);
    std::vector<double> const& key_times = function.key_times;
    bool const keyed = key_times.size() == count;
    if (discrete) {
        std::size_t index = 0;
        if (function.mode != Mode::Values && count == 2) {
            // From one value to another, taken one at a time: the second
            // from the half on, or its key time.
            double const change = keyed ? key_times[1] : 0.5;
            index = (past_half ? percent > change : percent >= change) ? 1 : 0;
        } else if (keyed) {
            for (std::size_t i = 0; i < count; ++i) {
                if (key_times[i] <= percent)
                    index = i;
            }
        } else {
            index = std::min(static_cast<std::size_t>(percent * static_cast<double>(count)), count - 1);
        }
        segment.from = segment.to = index;
        return segment;
    }
    if (function.calc_mode == SmilFunction::CalcMode::Paced && distances && distances->size() == count - 1) {
        double total = 0;
        for (double const distance : *distances)
            total += distance;
        if (total <= 0)
            return segment;
        double const wanted = percent * total;
        double passed = 0;
        for (std::size_t i = 0; i + 1 < count; ++i) {
            double const distance = (*distances)[i];
            if (wanted <= passed + distance || i + 2 == count) {
                segment.from = i;
                segment.to = i + 1;
                segment.progress = distance > 0 ? std::clamp((wanted - passed) / distance, 0.0, 1.0) : 1.0;
                return segment;
            }
            passed += distance;
        }
        return segment;
    }
    std::size_t index = 0;
    double progress = 0;
    if (keyed && function.calc_mode != SmilFunction::CalcMode::Paced) {
        for (std::size_t i = 0; i + 1 < count; ++i) {
            if (key_times[i] <= percent)
                index = i;
        }
        double const span = key_times[index + 1] - key_times[index];
        progress = span > 0 ? std::clamp((percent - key_times[index]) / span, 0.0, 1.0) : 1.0;
    } else {
        double const scaled = percent * static_cast<double>(count - 1);
        index = std::min(static_cast<std::size_t>(scaled), count - 2);
        progress = scaled - static_cast<double>(index);
    }
    if (function.calc_mode == SmilFunction::CalcMode::Spline && function.key_splines.size() == count - 1)
        progress = spline_at(function.key_splines[index], progress);
    segment.from = index;
    segment.to = index + 1;
    segment.progress = progress;
    return segment;
}

namespace {

// A list of numbers between semicolons, each within [0, 1]; a last
// semicolon with nothing after it is allowed. Nullopt when it is not one.
std::optional<std::vector<double>> parse_unit_list(std::string_view text, bool rising)
{
    std::vector<std::string_view> pieces = split(text, ';');
    if (pieces.size() > 1 && trim(pieces.back()).empty())
        pieces.pop_back();
    std::vector<double> numbers;
    for (std::string_view const piece : pieces) {
        std::optional<double> const number = whole_number(piece);
        if (!number || *number < 0 || *number > 1)
            return std::nullopt;
        if (rising && !numbers.empty() && *number < numbers.back())
            return std::nullopt;
        numbers.push_back(*number);
    }
    if (numbers.empty())
        return std::nullopt;
    return numbers;
}

// keySplines: sets of four numbers within [0, 1], the sets between
// semicolons, the numbers between spaces or commas.
std::optional<std::vector<std::array<double, 4>>> parse_key_splines(std::string_view text)
{
    std::vector<std::string_view> pieces = split(text, ';');
    if (pieces.size() > 1 && trim(pieces.back()).empty())
        pieces.pop_back();
    std::vector<std::array<double, 4>> splines;
    for (std::string_view piece : pieces) {
        piece = trim(piece);
        std::array<double, 4> spline {};
        std::size_t at = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            while (at < piece.size() && is_space(piece[at]))
                ++at;
            if (i > 0 && at < piece.size() && piece[at] == ',') {
                ++at;
                while (at < piece.size() && is_space(piece[at]))
                    ++at;
            }
            if (!scan_number(piece, at, spline[i]) || spline[i] < 0 || spline[i] > 1)
                return std::nullopt;
        }
        if (at != piece.size())
            return std::nullopt;
        splines.push_back(spline);
    }
    if (splines.empty())
        return std::nullopt;
    return splines;
}

// The path a shape is (SVG 2 §10: each basic shape's equivalent path), as
// path data, for a motion along it; a path's is its own. Empty for an
// element that is no shape. The lengths are read as user units.
using AttributeOf = std::function<std::string(dom::Element const&, std::string_view)>;

std::string shape_path(dom::Element const& shape, AttributeOf const& attribute = {})
{
    if (shape.namespace_uri() != dom::ns::svg)
        return {};
    // (`attribute`: the shape's attributes as something other than what is
    // written has them — its own animations.)
    auto const text_of = [&](dom::Element const& element, std::string_view name) {
        return attribute ? attribute(element, name) : svg::text_of(element, name);
    };
    std::string const& tag = shape.local_name();
    if (tag == "path")
        return text_of(shape, "d");
    auto const present = [&](std::string_view name) { return !trim(text_of(shape, name)).empty(); };
    auto const number = [&](std::string_view name) {
        std::string const written = text_of(shape, name);
        std::size_t at = 0;
        double value = 0;
        std::string_view const text = trim(written);
        return scan_number(text, at, value) ? value : 0.0;
    };
    auto const n = [](double value) { return number_text(value); };
    if (tag == "line")
        return "M" + n(number("x1")) + "," + n(number("y1")) + " L" + n(number("x2")) + "," + n(number("y2"));
    if (tag == "polyline" || tag == "polygon") {
        std::string const points = text_of(shape, "points");
        std::string data;
        std::string_view const text = trim(points);
        std::size_t at = 0;
        std::size_t count = 0;
        for (;;) {
            while (at < text.size() && (is_space(text[at]) || text[at] == ','))
                ++at;
            double x = 0;
            double y = 0;
            if (!scan_number(text, at, x))
                break;
            while (at < text.size() && (is_space(text[at]) || text[at] == ','))
                ++at;
            if (!scan_number(text, at, y))
                break;
            data += (count++ == 0 ? "M" : " L") + n(x) + "," + n(y);
        }
        if (count > 0 && tag == "polygon")
            data += " Z";
        return data;
    }
    if (tag == "rect") {
        double const x = number("x");
        double const y = number("y");
        double const width = number("width");
        double const height = number("height");
        if (width <= 0 || height <= 0)
            return {};
        return "M" + n(x) + "," + n(y) + " H" + n(x + width) + " V" + n(y + height) + " H" + n(x) + " Z";
    }
    if (tag == "circle" || tag == "ellipse") {
        double const cx = number("cx");
        double const cy = number("cy");
        // (An ellipse with one radius written takes it for both.)
        double const rx = tag == "circle" ? number("r") : present("rx") ? number("rx") : number("ry");
        double const ry = tag == "circle" ? rx : present("ry") ? number("ry") : rx;
        if (rx <= 0 || ry <= 0)
            return {};
        std::string const radii = n(rx) + "," + n(ry);
        return "M" + n(cx + rx) + "," + n(cy) + " A" + radii + " 0 0 1 " + n(cx) + "," + n(cy + ry) + " A" + radii + " 0 0 1 "
            + n(cx - rx) + "," + n(cy) + " A" + radii + " 0 0 1 " + n(cx) + "," + n(cy - ry) + " A" + radii + " 0 0 1 " + n(cx + rx)
            + "," + n(cy) + " Z";
    }
    return {};
}

SmilFunction read_function(dom::Element const& element, std::function<dom::Element const*(std::string_view)> const& by_id,
    dom::Element const** motion_shape = nullptr)
{
    using Mode = SmilFunction::Mode;
    using Kind = SmilFunction::Kind;
    using CalcMode = SmilFunction::CalcMode;
    SmilFunction function;
    std::string const& tag = element.local_name();
    function.kind = tag == "set" ? Kind::Set : tag == "animateTransform" ? Kind::Transform : tag == "animateMotion" ? Kind::Motion : Kind::Animate;
    std::optional<std::string_view> const to = attribute_of(element, "to");
    if (function.kind == Kind::Set) {
        if (to) {
            function.mode = Mode::To;
            function.values.emplace_back(trim(*to));
        }
        function.calc_mode = CalcMode::Discrete;
        return function;
    }
    std::optional<std::string_view> const values = attribute_of(element, "values");
    std::optional<std::string_view> const from = attribute_of(element, "from");
    std::optional<std::string_view> const by = attribute_of(element, "by");
    // A value written as nothing is no value — but for path data, where
    // nothing is the empty path.
    bool const empty_counts = trim(text_of(element, "attributeName")) == "d";
    auto const given = [&](std::optional<std::string_view> const& written) {
        return written && (empty_counts || !trim(*written).empty());
    };
    bool motion_path = false;
    if (function.kind == Kind::Motion) {
        // An <mpath> child's path first, then the path attribute, then
        // values, then from, to and by.
        for (dom::Node const* child : element.children()) {
            if (!child->is_element() || !static_cast<dom::Element const&>(*child).is_svg("mpath"))
                continue;
            std::optional<std::string_view> const href = href_of(static_cast<dom::Element const&>(*child));
            dom::Element const* const named = href && href->starts_with('#') ? by_id(href->substr(1)) : nullptr;
            if (named) {
                function.path = shape_path(*named);
                motion_path = !function.path.empty() || named->is_svg("path");
                if (motion_path && motion_shape)
                    *motion_shape = named;
            }
            break;
        }
        if (!motion_path) {
            if (std::optional<std::string_view> const path = attribute_of(element, "path")) {
                function.path = std::string(*path);
                motion_path = true;
            }
        }
        std::string const rotate_text = text_of(element, "rotate");
        std::string_view const rotate = trim(rotate_text);
        if (rotate == "auto")
            function.rotate = SmilFunction::Rotate::Auto;
        else if (rotate == "auto-reverse")
            function.rotate = SmilFunction::Rotate::AutoReverse;
        else if (std::optional<double> const angle = whole_number(rotate))
            function.rotate_angle = *angle;
    }
    if (motion_path) {
        function.mode = Mode::Path;
    } else if (values) {
        std::vector<std::string_view> pieces = split(*values, ';');
        // A last semicolon with nothing after it ends the list.
        if (pieces.size() > 1 && trim(pieces.back()).empty())
            pieces.pop_back();
        for (std::string_view const piece : pieces)
            function.values.emplace_back(trim(piece));
        if (function.values.size() == 1 && function.values[0].empty())
            function.values.clear();
        function.mode = function.values.empty() ? Mode::None : Mode::Values;
    } else if (given(to)) {
        if (given(from)) {
            function.mode = Mode::FromTo;
            function.values.emplace_back(trim(*from));
        } else {
            function.mode = Mode::To;
        }
        function.values.emplace_back(trim(*to));
    } else if (by && !trim(*by).empty()) {
        // (An amount of nothing is no amount, path data or not.)
        if (given(from)) {
            function.mode = Mode::FromBy;
            function.values.emplace_back(trim(*from));
        } else {
            function.mode = Mode::By;
        }
        function.values.emplace_back(trim(*by));
    }
    std::string const calc_mode_text = text_of(element, "calcMode");
    std::string_view const calc_mode = trim(calc_mode_text);
    function.calc_mode = function.kind == Kind::Motion ? CalcMode::Paced : CalcMode::Linear;
    if (calc_mode == "discrete")
        function.calc_mode = CalcMode::Discrete;
    else if (calc_mode == "linear")
        function.calc_mode = CalcMode::Linear;
    else if (calc_mode == "paced")
        function.calc_mode = CalcMode::Paced;
    else if (calc_mode == "spline")
        function.calc_mode = CalcMode::Spline;
    function.additive = trim(text_of(element, "additive")) == "sum";
    function.accumulate = trim(text_of(element, "accumulate")) == "sum";
    if (function.kind == Kind::Transform) {
        function.transform_type = std::string(trim(text_of(element, "type")));
        if (function.transform_type.empty())
            function.transform_type = "translate";
    }

    // How many values its timing runs between.
    std::size_t count = function.mode == Mode::To || function.mode == Mode::By ? 2 : function.values.size();
    if (function.kind == Kind::Motion) {
        if (std::optional<std::string_view> const key_points = attribute_of(element, "keyPoints")) {
            if (std::optional<std::vector<double>> points = parse_unit_list(*key_points, false)) {
                function.key_points = std::move(*points);
                count = function.key_points.size();
            } else {
                function.timing_valid = false;
            }
        }
    }
    // (Paced timing has no use for key times, but for a motion's key points.)
    bool const paced = function.calc_mode == CalcMode::Paced && function.key_points.empty();
    if (std::optional<std::string_view> const key_times = attribute_of(element, "keyTimes"); key_times && !paced) {
        std::optional<std::vector<double>> times = parse_unit_list(*key_times, true);
        // As many as there are values, from 0, and to 1 unless the values
        // are taken one at a time.
        if (!times || (function.kind != Kind::Motion && times->size() != count)
            || (!function.key_points.empty() && times->size() != count) || times->front() != 0
            || (function.calc_mode != CalcMode::Discrete && times->back() != 1)) {
            function.timing_valid = false;
        } else {
            function.key_times = std::move(*times);
        }
    }
    // Key points with no key times to say when have no meaning.
    if (!function.key_points.empty() && function.key_times.size() != function.key_points.size())
        function.key_points.clear();
    if (function.calc_mode == CalcMode::Spline) {
        std::optional<std::vector<std::array<double, 4>>> splines = parse_key_splines(text_of(element, "keySplines"));
        std::size_t const between = !function.key_times.empty() ? function.key_times.size() - 1 : count > 0 ? count - 1 : 0;
        if (!splines || splines->size() != between)
            function.timing_valid = false;
        else
            function.key_splines = std::move(*splines);
    }
    return function;
}

}

// --- Timing ----------------------------------------------------------------------

struct SmilTimeline::Timed {
    struct Condition {
        enum class Kind : std::uint8_t { Syncbase, Event, Repeat, AccessKey };
        Kind kind = Kind::Event;
        bool for_begin = true;
        std::string base_id; // empty: the animation's target (an event), or itself (a repeat)
        std::string name; // begin or end; the event's type
        double offset = 0;
        unsigned repeat = 0;
        Timed* base = nullptr; // the animation a begin, an end or a repeat is another's
        dom::Element const* event_base = nullptr;
    };
    struct Instance {
        enum class Origin : std::uint8_t { Attribute, Syncbase, Script, Event };
        double time = 0;
        Origin origin = Origin::Attribute;
        Timed const* base = nullptr;
        std::uint64_t base_interval = 0;
        std::size_t condition = 0;
    };
    struct Interval {
        double begin = unresolved;
        double end = unresolved;
        std::uint64_t serial = 0;
        // The end an interval before it was ended by, which does not end
        // this one too (see active_end).
        std::optional<double> skipped_end;
        bool begin_told = false; // its begin event has gone out, or was passed over in a seek
        bool end_told = false;
        bool resolved() const { return is_finite(begin); }
        bool same_times(Interval const& other) const { return begin == other.begin && end == other.end; }
    };
    enum class State : std::uint8_t { Inactive, Active, Frozen };
    enum class Restart : std::uint8_t { Always, WhenNotActive, Never };

    dom::Element* element = nullptr;
    dom::Element const* root = nullptr;
    std::size_t order = 0; // its place in the tree among the animation elements
    bool seen = false; // by the tree walk under way

    // The timing attributes as last read, and what they say.
    std::string written_begin, written_end, written_dur, written_repeat_count, written_repeat_dur, written_fill,
        written_restart, written_min, written_max;
    bool has_begin = false;
    bool has_end = false;
    bool read_once = false;
    std::vector<Condition> conditions;
    bool has_end_event_conditions = false;
    double dur = indefinite;
    std::optional<double> repeat_count; // indefinite for "indefinite"
    std::optional<double> repeat_dur;
    double min = 0;
    double max = indefinite;
    bool freeze = false;
    Restart restart = Restart::Always;

    std::vector<Instance> begins; // by time
    std::vector<Instance> ends;
    bool lists_changed = true;
    Interval interval; // the one running, or the next to
    Interval previous; // the last that ended
    bool had_interval = false;
    std::uint64_t next_serial = 1;
    State state = State::Inactive;
    unsigned told_repeat = 0; // the last iteration a repeat event went out for
    std::uint64_t repeat_interval = 0; // the interval those iterations are of
    double percent = 0;
    unsigned repeat = 0;
    double sampled_begin = 0; // when the interval it is sampled in began
    // Which interval it was active in at the last update, for a seek's events.
    std::optional<double> active_begin;

    // The value half, read again when the attributes change.
    std::shared_ptr<SmilFunction const> function;
    dom::Element const* target = nullptr;
    std::string attribute;
    bool css_only = false; // attributeType="CSS": a property or nothing
    dom::Element const* motion_shape = nullptr; // the shape an <animateMotion>'s <mpath> names

    std::vector<Timed*> dependents;

    static void insert(std::vector<Instance>& list, Instance instance)
    {
        auto const at = std::upper_bound(list.begin(), list.end(), instance.time,
            [](double time, Instance const& held) { return time < held.time; });
        list.insert(at, instance);
    }

    // The first time in a list at or after `minimum` (after it, when not
    // `inclusive`); unresolved when there is none.
    static double find(std::vector<Instance> const& list, double minimum, bool inclusive)
    {
        for (Instance const& instance : list) {
            if (instance.time > minimum || (inclusive && instance.time == minimum))
                return instance.time;
        }
        return unresolved;
    }

    void parse_list(std::string_view text, bool for_begin)
    {
        std::vector<Instance>& list = for_begin ? begins : ends;
        for (std::string_view piece : split(text, ';')) {
            piece = trim(piece);
            if (piece.empty())
                continue;
            if (piece == "indefinite") {
                // No time of its own; an end list is then open-ended.
                if (!for_begin)
                    insert(list, Instance { indefinite, Instance::Origin::Attribute, nullptr, 0, 0 });
                continue;
            }
            if (std::optional<double> const offset = parse_offset(piece)) {
                insert(list, Instance { *offset, Instance::Origin::Attribute, nullptr, 0, 0 });
                continue;
            }
            // A base and what happens to it, with an offset after a sign:
            // "id.begin+1s", "id.click", "click", "id.repeat(2)". A dot in
            // an id or an event's name is written with a backslash before it.
            std::size_t sign = std::string_view::npos;
            for (std::size_t i = 0; i < piece.size(); ++i) {
                if (piece[i] == '\\') {
                    ++i;
                    continue;
                }
                if (piece[i] == '+' || piece[i] == '-') {
                    sign = i;
                    break;
                }
            }
            Condition condition;
            condition.for_begin = for_begin;
            std::string_view what = piece;
            if (sign != std::string_view::npos) {
                std::optional<double> const offset = parse_offset(piece.substr(sign));
                if (!offset)
                    continue;
                condition.offset = *offset;
                what = trim(piece.substr(0, sign));
            }
            if (what.empty())
                continue;
            std::string id;
            std::string name;
            bool dotted = false;
            for (std::size_t i = 0; i < what.size(); ++i) {
                if (what[i] == '\\' && i + 1 < what.size()) {
                    (dotted ? name : id) += what[++i];
                    continue;
                }
                if (what[i] == '.' && !dotted) {
                    dotted = true;
                    continue;
                }
                (dotted ? name : id) += what[i];
            }
            if (!dotted) {
                name = std::move(id);
                id.clear();
            }
            if (name.empty() || (dotted && id.empty()))
                continue;
            if (name.starts_with("repeat(") && name.ends_with(')')) {
                std::string_view const count = std::string_view(name).substr(7, name.size() - 8);
                if (count.empty() || !std::all_of(count.begin(), count.end(), is_digit))
                    continue;
                condition.kind = Condition::Kind::Repeat;
                condition.repeat = static_cast<unsigned>(std::strtoul(std::string(count).c_str(), nullptr, 10));
            } else if (dotted && (name == "begin" || name == "end")) {
                condition.kind = Condition::Kind::Syncbase;
            } else if (name.starts_with("accessKey(")) {
                condition.kind = Condition::Kind::AccessKey;
            } else if (name.starts_with("wallclock(")) {
                continue;
            } else {
                condition.kind = Condition::Kind::Event;
            }
            condition.base_id = std::move(id);
            condition.name = std::move(name);
            if (!for_begin && condition.kind != Condition::Kind::Syncbase)
                has_end_event_conditions = true;
            conditions.push_back(std::move(condition));
        }
    }

    // Reads the timing attributes; true when the begin or end list changed
    // (the conditions and the instance times are then made again).
    bool read_timing()
    {
        auto const changed = [&](std::string& held, std::string_view name) {
            std::string now = text_of(*element, name);
            if (now == held)
                return false;
            held = std::move(now);
            return true;
        };
        bool const had_begin = has_begin;
        bool const had_end = has_end;
        has_begin = element->find_attribute("begin") != nullptr;
        has_end = element->find_attribute("end") != nullptr;
        bool lists = changed(written_begin, "begin");
        lists = changed(written_end, "end") || lists;
        lists = lists || had_begin != has_begin || had_end != has_end || !read_once;
        bool other = changed(written_dur, "dur");
        other = changed(written_repeat_count, "repeatCount") || other;
        other = changed(written_repeat_dur, "repeatDur") || other;
        other = changed(written_fill, "fill") || other;
        other = changed(written_restart, "restart") || other;
        other = changed(written_min, "min") || other;
        other = changed(written_max, "max") || other;
        if (other || !read_once) {
            dur = indefinite;
            if (std::optional<double> const clock = parse_clock_value(written_dur); clock && *clock > 0)
                dur = std::min(*clock, longest);
            repeat_count.reset();
            if (trim(written_repeat_count) == "indefinite")
                repeat_count = indefinite;
            else if (std::optional<double> const count = whole_number(written_repeat_count); count && *count > 0)
                repeat_count = *count;
            repeat_dur.reset();
            if (trim(written_repeat_dur) == "indefinite")
                repeat_dur = indefinite;
            else if (std::optional<double> const clock = parse_clock_value(written_repeat_dur); clock && *clock > 0)
                repeat_dur = std::min(*clock, longest);
            min = 0;
            if (std::optional<double> const clock = parse_clock_value(written_min); clock && *clock >= 0)
                min = *clock;
            max = indefinite;
            if (std::optional<double> const clock = parse_clock_value(written_max); clock && *clock > 0)
                max = *clock;
            freeze = trim(written_fill) == "freeze";
            std::string_view const again = trim(written_restart);
            restart = again == "never" ? Restart::Never : again == "whenNotActive" ? Restart::WhenNotActive : Restart::Always;
            lists_changed = true;
        }
        if (lists) {
            // The times the attributes gave go; those a script or an event
            // gave stay (they belong to no attribute).
            auto const written = [](Instance const& instance) {
                return instance.origin == Instance::Origin::Attribute || instance.origin == Instance::Origin::Syncbase;
            };
            std::erase_if(begins, written);
            std::erase_if(ends, written);
            conditions.clear();
            has_end_event_conditions = false;
            // No begin attribute is a begin at zero.
            parse_list(has_begin ? std::string_view(written_begin) : std::string_view("0"), true);
            if (has_end)
                parse_list(written_end, false);
            lists_changed = true;
        }
        read_once = true;
        return lists;
    }

    // How long the simple duration is repeated for (SMIL 3.0 §5.4.4,
    // "Intermediate Active Duration").
    double repeating_duration() const
    {
        if (!repeat_count && !repeat_dur)
            return dur;
        double by_count = indefinite;
        if (repeat_count && is_finite(*repeat_count) && is_finite(dur))
            by_count = dur * *repeat_count;
        double const by_dur = repeat_dur ? *repeat_dur : indefinite;
        return std::min(by_count, by_dur);
    }

    // When an interval that begins at `begin` ends: indefinite for never,
    // unresolved when the end list has nothing to end it with and never will.
    double active_end(double begin, std::optional<double> skip_end) const
    {
        double resolved_end = indefinite;
        bool constrained = false;
        if (has_end) {
            double end = find(ends, begin, true);
            // An end that already ended an interval at this very time does
            // not end the next one too.
            if (skip_end && end == *skip_end)
                end = find(ends, end, false);
            if (end == unresolved) {
                if (!ends.empty() && !has_end_event_conditions)
                    return unresolved;
            } else {
                resolved_end = end;
                constrained = true;
            }
        }
        double active = 0;
        if (constrained && !is_finite(dur) && !repeat_count && !repeat_dur)
            active = is_finite(resolved_end) ? resolved_end - begin : indefinite;
        else if (!is_finite(resolved_end))
            active = repeating_duration();
        else
            active = std::min(repeating_duration(), resolved_end - begin);
        double low = min;
        double high = max;
        if (low > high) {
            low = 0;
            high = indefinite;
        }
        active = std::min(high, std::max(low, active));
        return is_finite(active) ? std::min(begin + active, longest) : indefinite;
    }

    // SMIL 3.0 §5.4.5: the first interval, and the one after `interval`.
    Interval first_interval() const
    {
        double begin_after = earliest;
        bool inclusive = true;
        std::optional<double> used_end;
        for (std::size_t guard = 0; guard <= begins.size() + 1; ++guard) {
            double const begin = find(begins, begin_after, inclusive);
            if (!is_finite(begin))
                return {};
            double const end = active_end(begin, used_end && *used_end == begin ? used_end : std::nullopt);
            if (end == unresolved)
                return {};
            // One that is over before the document begins does not count,
            // but for one of no length right at its beginning.
            if (end > 0 || (begin == 0 && end == 0)) {
                Interval found;
                found.begin = begin;
                found.end = cut_by_restart(begin, end);
                if (used_end && *used_end == begin)
                    found.skipped_end = used_end;
                return found;
            }
            begin_after = end;
            inclusive = false;
            used_end = end;
        }
        return {};
    }

    Interval next_interval(Interval const& after) const
    {
        // (An interval of no length is followed by one that begins later,
        // so that the same instant cannot begin intervals without end.)
        double const begin = find(begins, after.end, after.end > after.begin);
        if (!is_finite(begin))
            return {};
        double const end = active_end(begin, after.end);
        if (end == unresolved)
            return {};
        Interval found;
        found.begin = begin;
        found.end = cut_by_restart(begin, end);
        found.skipped_end = after.end;
        return found;
    }

    // restart="always": a later begin ends the interval where it begins.
    double cut_by_restart(double begin, double end) const
    {
        if (restart != Restart::Always)
            return end;
        double const again = find(begins, begin, false);
        return again < end ? again : end;
    }

    // The interval `time` falls in or last fell in.
    Interval const& sampled(double time) const { return interval.resolved() && interval.begin <= time ? interval : previous; }

    // How far through the simple duration, and how many iterations in.
    void measure(Interval const& within, double time)
    {
        percent = 0;
        repeat = 0;
        if (!is_finite(dur))
            return;
        double const repeating = repeating_duration();
        double active = std::max(0.0, std::min(time, within.end) - within.begin);
        bool at_end = time >= within.end;
        if (active >= repeating) {
            // Held past its repeats by min, or frozen.
            active = repeating;
            at_end = true;
        }
        double const iterations = active / dur;
        double whole = std::floor(iterations + 1e-9);
        double part = iterations - whole;
        if (part < 1e-9)
            part = 0;
        if (at_end && part == 0 && whole > 0) {
            // It ended on the last instant of an iteration: that
            // iteration's last value, not the next one's first.
            whole -= 1;
            part = 1;
        }
        percent = std::clamp(part, 0.0, 1.0);
        repeat = static_cast<unsigned>(std::min(whole, 4e9));
    }
};


namespace {

using Timed = SmilTimeline::Timed;


// Gives a base's interval to the animations that begin or end by it: each
// of their conditions on it has one time for each interval of the base,
// which moves when the interval does.
void notify(Timed& base)
{
    for (Timed* const dependent : base.dependents) {
        for (std::size_t i = 0; i < dependent->conditions.size(); ++i) {
            Timed::Condition const& condition = dependent->conditions[i];
            if (condition.kind != Timed::Condition::Kind::Syncbase || condition.base != &base)
                continue;
            double time = condition.name == "begin" ? base.interval.begin : base.interval.end;
            std::vector<Timed::Instance>& list = condition.for_begin ? dependent->begins : dependent->ends;
            auto const held = std::find_if(list.begin(), list.end(), [&](Timed::Instance const& instance) {
                return instance.origin == Timed::Instance::Origin::Syncbase && instance.base == &base
                    && instance.base_interval == base.interval.serial && instance.condition == i;
            });
            if (!is_finite(time)) {
                if (held != list.end()) {
                    list.erase(held);
                    dependent->lists_changed = true;
                }
                continue;
            }
            time += condition.offset;
            if (held != list.end()) {
                if (held->time == time)
                    continue;
                list.erase(held);
            }
            Timed::insert(list, Timed::Instance { time, Timed::Instance::Origin::Syncbase, &base, base.interval.serial, i });
            dependent->lists_changed = true;
        }
    }
}

// Takes back the times an interval gave that turned out not to be.
void retract(Timed& base, std::uint64_t serial)
{
    for (Timed* const dependent : base.dependents) {
        for (std::vector<Timed::Instance>* const list : { &dependent->begins, &dependent->ends }) {
            std::size_t const erased = std::erase_if(*list, [&](Timed::Instance const& instance) {
                return instance.origin == Timed::Instance::Origin::Syncbase && instance.base == &base
                    && instance.base_interval == serial;
            });
            if (erased > 0)
                dependent->lists_changed = true;
        }
    }
}

// An iteration of the base began: "id.repeat(n)" conditions get their time.
void notify_repeat(Timed& base, Timed::Interval const& within, unsigned iteration)
{
    for (Timed* const dependent : base.dependents) {
        for (std::size_t i = 0; i < dependent->conditions.size(); ++i) {
            Timed::Condition const& condition = dependent->conditions[i];
            if (condition.kind != Timed::Condition::Kind::Repeat || condition.base != &base || condition.repeat != iteration)
                continue;
            std::vector<Timed::Instance>& list = condition.for_begin ? dependent->begins : dependent->ends;
            double const time = within.begin + static_cast<double>(iteration) * base.dur + condition.offset;
            bool const held = std::any_of(list.begin(), list.end(), [&](Timed::Instance const& instance) {
                return instance.origin == Timed::Instance::Origin::Syncbase && instance.base == &base
                    && instance.base_interval == within.serial && instance.condition == i;
            });
            if (held)
                continue;
            Timed::insert(list, Timed::Instance { time, Timed::Instance::Origin::Syncbase, &base, within.serial, i });
            dependent->lists_changed = true;
        }
    }
}

void tell_begin(Timed& timed, Timed::Interval& interval, bool silent, std::vector<SmilEvent>& events)
{
    if (interval.begin_told)
        return;
    interval.begin_told = true;
    if (!silent)
        events.push_back(SmilEvent { timed.element, SmilEvent::Kind::Begin, 0 });
}

void tell_end(Timed& timed, Timed::Interval& interval, bool silent, std::vector<SmilEvent>& events)
{
    if (interval.end_told)
        return;
    interval.end_told = true;
    if (!silent)
        events.push_back(SmilEvent { timed.element, SmilEvent::Kind::End, 0 });
    // (The times a script gave stay in the lists, as the engines keep
    // them: a clock set back to before one of them begins it again.)
}

// Brings an animation's intervals to `time`: the first one found, one not
// yet begun found again when its lists changed, a running one's end moved,
// an ended one followed by the next. True when an interval came or moved,
// which the animations that depend on it then have to hear of.
bool resolve(Timed& timed, double time, bool silent, std::vector<SmilEvent>& events)
{
    using Interval = Timed::Interval;
    auto const find_interval = [&]() -> Interval {
        if (!timed.previous.resolved())
            return timed.first_interval();
        if (timed.restart == Timed::Restart::Never)
            return {};
        return timed.next_interval(timed.previous);
    };
    bool moved = false;
    for (int guard = 0; guard < 256; ++guard) {
        Interval& current = timed.interval;
        bool const lists = timed.lists_changed;
        timed.lists_changed = false;
        if (!current.resolved()) {
            Interval found = find_interval();
            if (!found.resolved())
                break;
            found.serial = timed.next_serial++;
            current = found;
            notify(timed);
            moved = true;
            continue;
        }
        if (current.begin > time) {
            if (!lists)
                break;
            Interval found = find_interval();
            if (found.same_times(current))
                break;
            retract(timed, current.serial);
            current = {};
            moved = true;
            if (!found.resolved())
                break;
            found.serial = timed.next_serial++;
            current = found;
            notify(timed);
            continue;
        }
        if (current.end > time) {
            if (!lists)
                break;
            // The time it began at is no longer one of its begin times (the
            // attribute was written again): the interval is not, either.
            if (std::none_of(timed.begins.begin(), timed.begins.end(),
                    [&](Timed::Instance const& instance) { return instance.time == current.begin; })) {
                tell_begin(timed, current, silent, events);
                tell_end(timed, current, silent, events);
                retract(timed, current.serial);
                current = {};
                moved = true;
                continue;
            }
            double end = timed.active_end(current.begin, current.skipped_end);
            if (end == unresolved)
                end = current.end;
            end = timed.cut_by_restart(current.begin, end);
            if (end == current.end)
                break;
            current.end = end;
            notify(timed);
            moved = true;
            continue;
        }
        if (timed.restart == Timed::Restart::Never)
            break;
        Interval next = timed.next_interval(current);
        if (!next.resolved())
            break;
        tell_begin(timed, current, silent, events);
        tell_end(timed, current, silent, events);
        timed.previous = current;
        next.serial = timed.next_serial++;
        current = next;
        notify(timed);
        moved = true;
    }
    return moved;
}

// What the animation is at `time` — active, frozen or neither, and how far
// along — with the events that come of it. In a seek only the difference
// between where it was and where it is now is told (SVG Animations, "the
// effect of seeking"): intervals passed over begin and end in silence.
void settle(Timed& timed, double time, bool silent, std::vector<SmilEvent>& events)
{
    using State = Timed::State;
    Timed::Interval const& within = timed.sampled(time);
    State state = State::Inactive;
    if (within.resolved() && within.begin <= time)
        state = time < within.end ? State::Active : timed.freeze ? State::Frozen : State::Inactive;
    std::optional<double> const active = state == State::Active ? std::optional<double>(within.begin) : std::nullopt;
    if (silent) {
        bool const other = active.has_value() != timed.active_begin.has_value() || (active && *active != *timed.active_begin);
        if (timed.active_begin && other)
            events.push_back(SmilEvent { timed.element, SmilEvent::Kind::End, 0 });
        if (active && other)
            events.push_back(SmilEvent { timed.element, SmilEvent::Kind::Begin, 0 });
    }
    for (Timed::Interval* const interval : { &timed.previous, &timed.interval }) {
        if (!interval->resolved())
            continue;
        if (interval->begin <= time)
            tell_begin(timed, *interval, silent, events);
        if (interval->end <= time)
            tell_end(timed, *interval, silent, events);
    }
    timed.active_begin = active;
    timed.state = state;
    if (state == State::Inactive) {
        timed.percent = 0;
        timed.repeat = 0;
        return;
    }
    timed.sampled_begin = within.begin;
    timed.measure(within, time);
    if (within.serial != timed.repeat_interval) {
        timed.repeat_interval = within.serial;
        timed.told_repeat = 0;
    }
    if (state != State::Active || timed.repeat <= timed.told_repeat)
        return;
    // (An animation of a very short duration seen again after a long while
    // has more iterations behind it than anything waits to hear of.)
    unsigned const first = std::max(timed.told_repeat + 1, timed.repeat > 64 ? timed.repeat - 64 : 0);
    for (unsigned iteration = first; iteration <= timed.repeat; ++iteration) {
        if (!silent)
            events.push_back(SmilEvent { timed.element, SmilEvent::Kind::Repeat, static_cast<int>(iteration) });
        notify_repeat(timed, within, iteration);
    }
    timed.told_repeat = timed.repeat;
}

// --- Attribute values --------------------------------------------------------------

enum class AttributeType : std::uint8_t {
    Number,
    Length,
    NumberList,
    LengthList,
    Points,
    NumberPair,
    Integer,
    IntegerPair,
    Rect,
    Orient,
    Discrete,
    Transform,
};

bool one_of(std::string_view name, std::initializer_list<std::string_view> names)
{
    return std::find(names.begin(), names.end(), name) != names.end();
}

// What kind of value an attribute of the target takes (the SVG DOM's
// animated types, SVG 2 and Filter Effects).
AttributeType attribute_type(dom::Element const& target, std::string_view name)
{
    using T = AttributeType;
    std::string const& tag = target.local_name();
    bool const text_positioning = one_of(tag, { "text", "tspan", "tref", "altGlyph" });
    bool const light = one_of(tag, { "fePointLight", "feSpotLight", "feDistantLight" });
    if (one_of(name, { "transform", "gradientTransform", "patternTransform" }))
        return T::Transform;
    if (name == "x" || name == "y")
        return text_positioning ? T::LengthList : light ? T::Number : T::Length;
    if (name == "dx" || name == "dy")
        return text_positioning ? T::LengthList : T::Number;
    if (name == "rotate")
        return text_positioning ? T::NumberList : T::Discrete;
    if (one_of(name, { "width", "height", "x1", "y1", "x2", "y2", "cx", "cy", "r", "rx", "ry", "fx", "fy", "fr", "markerWidth",
            "markerHeight", "refX", "refY", "textLength", "startOffset" }))
        return T::Length;
    if (one_of(name, { "offset", "pathLength", "k1", "k2", "k3", "k4", "scale", "seed", "surfaceScale", "specularConstant",
            "specularExponent", "diffuseConstant", "limitingConeAngle", "azimuth", "elevation", "pointsAtX", "pointsAtY",
            "pointsAtZ", "z", "amplitude", "exponent", "slope", "intercept", "bias", "divisor" }))
        return T::Number;
    if (one_of(name, { "stdDeviation", "baseFrequency", "kernelUnitLength", "radius" }))
        return T::NumberPair;
    if (name == "order")
        return T::IntegerPair;
    if (one_of(name, { "numOctaves", "targetX", "targetY" }))
        return T::Integer;
    if (one_of(name, { "tableValues", "kernelMatrix" }) || (name == "values" && tag == "feColorMatrix"))
        return T::NumberList;
    if (name == "points")
        return T::Points;
    if (name == "viewBox")
        return T::Rect;
    if (name == "orient")
        return T::Orient;
    return T::Discrete;
}

struct AttributeValue {
    struct Item {
        double number = 0;
        std::string unit;
    };
    std::vector<Item> items;
    // A value taken whole (a keyword, a string); or, for a transform, the
    // list under `part` as it is written.
    std::string text;
    bool discrete = false;
    // A transform an animation gives: its one function, by its type and
    // its numbers.
    bool has_part = false;
    std::string part_type;
    std::array<double, 3> part {};
    std::size_t part_count = 0;
};

class AttributeOperations {
public:
    using Value = AttributeValue;
    using Item = AttributeValue::Item;

    using ContextOf = std::function<SmilTimeline::LengthContext(dom::Element const&)>;
    AttributeOperations(dom::Element const& target, std::string_view name, ContextOf const& context_of)
        : m_target(target)
        , m_name(name)
        , m_type(attribute_type(target, name))
        , m_context_of(context_of)
    {
    }

    AttributeType type() const { return m_type; }
    void enter(SmilFunction const& function) { m_function = &function; }
    bool interpolates() const { return m_type != AttributeType::Discrete; }

    std::optional<Value> parse(std::string_view written) const
    {
        using T = AttributeType;
        written = trim(written);
        Value value;
        if (m_type == T::Discrete) {
            value.discrete = true;
            value.text = std::string(written);
            return value;
        }
        if (m_type == T::Orient && (written == "auto" || written == "auto-start-reverse")) {
            value.discrete = true;
            value.text = std::string(written);
            return value;
        }
        // Numbers, each with the unit written after it, between spaces
        // and commas.
        std::size_t at = 0;
        while (at < written.size()) {
            Item item;
            if (!scan_number(written, at, item.number))
                return std::nullopt;
            std::size_t const unit = at;
            while (at < written.size() && (written[at] == '%' || (written[at] >= 'a' && written[at] <= 'z') || (written[at] >= 'A' && written[at] <= 'Z')))
                ++at;
            item.unit = std::string(written.substr(unit, at - unit));
            for (char& c : item.unit)
                c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
            value.items.push_back(std::move(item));
            while (at < written.size() && is_space(written[at]))
                ++at;
            if (at < written.size() && written[at] == ',') {
                ++at;
                while (at < written.size() && is_space(written[at]))
                    ++at;
                if (at == written.size())
                    return std::nullopt; // a comma with nothing after it
            }
        }
        std::size_t const count = value.items.size();
        auto const units = [&](std::initializer_list<std::string_view> allowed) {
            return std::all_of(value.items.begin(), value.items.end(),
                [&](Item const& item) { return item.unit.empty() || one_of(item.unit, allowed); });
        };
        auto const lengths = [&] { return units({ "px", "em", "ex", "in", "cm", "mm", "pt", "pc", "%" }); };
        auto const whole = [&] {
            return std::all_of(value.items.begin(), value.items.end(),
                [](Item const& item) { return item.number == std::floor(item.number); });
        };
        switch (m_type) {
        case T::Number:
            if (count != 1)
                return std::nullopt;
            // A gradient stop's offset may be a percentage: the same number.
            if (m_name == "offset" && value.items[0].unit == "%") {
                value.items[0].number /= 100;
                value.items[0].unit.clear();
            }
            return units({}) ? std::optional<Value>(value) : std::nullopt;
        case T::Length:
            return count == 1 && lengths() ? std::optional<Value>(value) : std::nullopt;
        case T::NumberList:
            return units({}) ? std::optional<Value>(value) : std::nullopt;
        case T::LengthList:
            return lengths() ? std::optional<Value>(value) : std::nullopt;
        case T::Points:
            return count % 2 == 0 && units({}) ? std::optional<Value>(value) : std::nullopt;
        case T::NumberPair:
            if ((count != 1 && count != 2) || !units({}))
                return std::nullopt;
            // One number is both of the pair.
            if (count == 1)
                value.items.push_back(value.items[0]);
            return value;
        case T::Integer:
            return count == 1 && units({}) && whole() ? std::optional<Value>(value) : std::nullopt;
        case T::IntegerPair:
            if ((count != 1 && count != 2) || !units({}) || !whole())
                return std::nullopt;
            if (count == 1)
                value.items.push_back(value.items[0]);
            return value;
        case T::Rect:
            // (A by-amount may take from the width and the height.)
            return count == 4 && units({}) ? std::optional<Value>(value) : std::nullopt;
        case T::Orient: {
            if (count != 1 || !units({ "deg", "rad", "grad" }))
                return std::nullopt;
            return value;
        }
        case T::Transform: {
            // What an <animateTransform> writes: the numbers of one
            // function of its type.
            if (!m_function || !units({}))
                return std::nullopt;
            std::string const& type = m_function->transform_type;
            bool const fits = type == "translate" || type == "scale" ? count == 1 || count == 2
                : type == "rotate"                                   ? count == 1 || count == 3
                : type == "skewX" || type == "skewY"                 ? count == 1
                                                                     : false;
            if (!fits)
                return std::nullopt;
            Value part;
            part.has_part = true;
            part.part_type = type;
            part.part_count = count;
            for (std::size_t i = 0; i < count; ++i)
                part.part[i] = value.items[i].number;
            // The numbers left out: a scale's second is its first, a
            // translation's second and a rotation's center are zero.
            if (type == "scale" && count == 1)
                part.part[1] = part.part[0];
            if (type != "rotate" && type != "skewX" && type != "skewY")
                part.part_count = 2;
            return part;
        }
        case T::Discrete:
            break;
        }
        return std::nullopt;
    }

    std::optional<Value> interpolate(Value const& a, Value const& b, double p) const
    {
        if (a.discrete || b.discrete)
            return std::nullopt;
        if (b.has_part) {
            // From another function of the same type, or (a to-animation
            // over the transforms under it) from none.
            Value out = b;
            bool const from_part = a.has_part && a.text.empty();
            out.part_count = std::max(b.part_count, from_part ? a.part_count : 0);
            for (std::size_t i = 0; i < 3; ++i) {
                double const from = from_part ? a.part[i] : 0.0;
                out.part[i] = from + (b.part[i] - from) * p;
            }
            return out;
        }
        if (a.has_part || a.items.size() != b.items.size())
            return std::nullopt;
        return combine(a, b, p <= 0.5, [p](double from, double to) { return from + (to - from) * p; });
    }

    std::optional<Value> accumulate(Value const& a, Value const& b, double count) const
    {
        if (a.discrete || b.discrete)
            return std::nullopt;
        if (a.has_part != b.has_part)
            return std::nullopt;
        if (a.has_part) {
            Value out = a;
            out.part_count = std::max(a.part_count, b.part_count);
            for (std::size_t i = 0; i < 3; ++i)
                out.part[i] = a.part[i] + b.part[i] * count;
            return out;
        }
        if (a.items.size() != b.items.size())
            return std::nullopt;
        return combine(a, b, true, [count](double under, double more) { return under + more * count; });
    }

    std::optional<Value> add(Value const& under, Value const& value) const
    {
        if (under.discrete || value.discrete)
            return std::nullopt;
        if (m_type == AttributeType::Transform) {
            // The function after the transforms under it.
            if (!value.has_part)
                return std::nullopt;
            Value out = value;
            out.text = text(under);
            return out;
        }
        if (under.items.size() != value.items.size())
            return std::nullopt;
        return combine(under, value, true, [](double below, double more) { return below + more; });
    }

    std::optional<double> distance(Value const& a, Value const& b) const
    {
        if (a.discrete || b.discrete)
            return std::nullopt;
        if (a.has_part && b.has_part) {
            // Rotations and skews by their angle, the others as points.
            bool const angle = a.part_type != "translate" && a.part_type != "scale";
            return angle ? std::abs(a.part[0] - b.part[0]) : std::hypot(a.part[0] - b.part[0], a.part[1] - b.part[1]);
        }
        if (a.has_part || b.has_part || a.items.size() != b.items.size())
            return std::nullopt;
        if (a.items.size() == 1)
            return std::abs(user(a.items[0], 0) - user(b.items[0], 0));
        if (a.items.size() == 2)
            return std::hypot(user(a.items[0], 0) - user(b.items[0], 0), user(a.items[1], 1) - user(b.items[1], 1));
        return std::nullopt;
    }

    // The attribute's base value: what is written on the target, or what
    // the attribute is when it is absent.
    std::optional<Value> base() const
    {
        using T = AttributeType;
        dom::Attr const* const written = m_target.find_attribute(m_name);
        if (m_type == T::Transform) {
            Value value;
            if (written)
                value.text = std::string(trim(written->value));
            return value;
        }
        if (written) {
            if (std::optional<Value> value = parse(written->value))
                return value;
        }
        if (m_type == T::Number || m_type == T::Length || m_type == T::Integer || m_type == T::Orient) {
            Value value;
            value.items.push_back(Item {});
            return value;
        }
        return std::nullopt;
    }

    std::string text(Value const& value) const
    {
        using T = AttributeType;
        if (value.discrete)
            return value.text;
        if (m_type == T::Transform) {
            std::string out = value.text;
            if (!value.has_part)
                return out;
            if (!out.empty())
                out += ' ';
            out += value.part_type + "(";
            for (std::size_t i = 0; i < value.part_count; ++i)
                out += (i > 0 ? " " : "") + number_text(value.part[i]);
            return out + ")";
        }
        bool const integers = m_type == T::Integer || m_type == T::IntegerPair;
        std::string out;
        for (std::size_t i = 0; i < value.items.size(); ++i) {
            if (i > 0)
                out += m_type == T::Points && i % 2 == 1 ? "," : " ";
            Item const& item = value.items[i];
            out += number_text(integers ? std::round(item.number) : item.number) + item.unit;
        }
        return out;
    }

private:
    // Two values of as many items, item by item: in the unit they share;
    // written in different ones, joined in user units and said in the
    // unit of the first or of the second.
    template <typename Joined>
    std::optional<Value> combine(Value const& a, Value const& b, bool first_unit, Joined const& joined) const
    {
        Value out;
        out.items.reserve(a.items.size());
        for (std::size_t i = 0; i < a.items.size(); ++i) {
            Item item;
            if (a.items[i].unit == b.items[i].unit) {
                item.number = joined(a.items[i].number, b.items[i].number);
                item.unit = a.items[i].unit;
            } else {
                item.unit = first_unit ? a.items[i].unit : b.items[i].unit;
                Item one;
                one.number = 1;
                one.unit = item.unit;
                double const per_unit = user(one, i);
                double const in_user = joined(user(a.items[i], i), user(b.items[i], i));
                if (per_unit != 0) {
                    item.number = in_user / per_unit;
                } else {
                    item.number = in_user;
                    item.unit.clear();
                }
            }
            out.items.push_back(std::move(item));
        }
        return out;
    }

    // A length in user units. A percentage is of the viewport's width or
    // height by which way the attribute measures (in a list of x and y
    // pairs, by its place), or of its diagonal over √2 for neither.
    double user(Item const& item, std::size_t index) const
    {
        std::string const& unit = item.unit;
        if (unit.empty() || unit == "px")
            return item.number;
        if (unit == "in")
            return item.number * 96;
        if (unit == "cm")
            return item.number * 96 / 2.54;
        if (unit == "mm")
            return item.number * 96 / 25.4;
        if (unit == "pt")
            return item.number * 96 / 72;
        if (unit == "pc")
            return item.number * 16;
        // Angles meet in degrees.
        if (unit == "deg")
            return item.number;
        if (unit == "rad")
            return item.number * 180.0 / 3.14159265358979323846;
        if (unit == "grad")
            return item.number * 0.9;
        if (!m_context)
            m_context = m_context_of ? m_context_of(m_target) : SmilTimeline::LengthContext {};
        if (unit == "em")
            return item.number * m_context->font_size;
        if (unit == "ex")
            return item.number * m_context->x_height;
        if (unit == "%") {
            bool const across = one_of(m_name, { "x", "x1", "x2", "cx", "fx", "dx", "width", "rx", "refX", "markerWidth", "startOffset", "textLength" });
            bool const down = one_of(m_name, { "y", "y1", "y2", "cy", "fy", "dy", "height", "ry", "refY", "markerHeight" });
            (void)index;
            double const of = across ? m_context->viewport_width
                : down                 ? m_context->viewport_height
                                       : std::hypot(m_context->viewport_width, m_context->viewport_height) / std::sqrt(2.0);
            return item.number / 100 * of;
        }
        return item.number;
    }

    dom::Element const& m_target;
    std::string_view m_name;
    AttributeType m_type;
    ContextOf const& m_context_of;
    SmilFunction const* m_function = nullptr;
    mutable std::optional<SmilTimeline::LengthContext> m_context;
};

// --- <animateMotion> ---------------------------------------------------------------

struct MotionPoint {
    double x = 0;
    double y = 0;
    double angle = 0; // degrees, of the path's direction there
};

// The path a motion follows, and how far along it each of its vertices is.
struct MotionPath {
    Path path;
    double length = 0;
    struct Vertex {
        double distance = 0;
        Point point;
    };
    std::vector<Vertex> vertices;
};

std::optional<std::pair<double, double>> parse_pair(std::string_view text)
{
    text = trim(text);
    std::size_t at = 0;
    double x = 0;
    double y = 0;
    if (!scan_number(text, at, x))
        return std::nullopt;
    while (at < text.size() && is_space(text[at]))
        ++at;
    if (at < text.size() && text[at] == ',')
        ++at;
    while (at < text.size() && is_space(text[at]))
        ++at;
    if (at == text.size())
        return std::make_pair(x, 0.0);
    if (!scan_number(text, at, y) || at != text.size())
        return std::nullopt;
    return std::make_pair(x, y);
}

std::optional<MotionPath> motion_path(SmilFunction const& function)
{
    using Mode = SmilFunction::Mode;
    MotionPath motion;
    if (function.mode == Mode::Path) {
        motion.path = parse_path_data(function.path);
    } else {
        // Points: from one to the next; a to- or a by-motion starts where
        // the target is.
        std::vector<std::pair<double, double>> points;
        if (function.mode == Mode::To || function.mode == Mode::By)
            points.emplace_back(0.0, 0.0);
        for (std::string const& written : function.values) {
            std::optional<std::pair<double, double>> const point = parse_pair(written);
            if (!point)
                return std::nullopt;
            points.push_back(*point);
        }
        if (function.mode == Mode::FromBy && points.size() == 2) {
            points[1].first += points[0].first;
            points[1].second += points[0].second;
        }
        for (std::size_t i = 0; i < points.size(); ++i) {
            Path::Segment segment {};
            segment.verb = i == 0 ? Path::Verb::Move : Path::Verb::Line;
            segment.p1 = Point { static_cast<float>(points[i].first), static_cast<float>(points[i].second) };
            motion.path.segments.push_back(segment);
        }
    }
    if (motion.path.segments.empty())
        return std::nullopt;
    // Each vertex — where a segment ends, a moveto or a closepath among
    // them — with how far along it is: the path up to it, measured.
    Path so_far;
    Point start;
    for (Path::Segment const& segment : motion.path.segments) {
        so_far.segments.push_back(segment);
        MotionPath::Vertex vertex;
        vertex.distance = static_cast<double>(path_length(so_far));
        switch (segment.verb) {
        case Path::Verb::Move:
            start = segment.p1;
            vertex.point = segment.p1;
            break;
        case Path::Verb::Line:
            vertex.point = segment.p1;
            break;
        case Path::Verb::Cubic:
            vertex.point = segment.p3;
            break;
        case Path::Verb::Close:
            vertex.point = start;
            break;
        }
        // (An arc is several cubics and one segment.)
        if (segment.verb == Path::Verb::Cubic && segment.continues && !motion.vertices.empty())
            motion.vertices.back() = vertex;
        else
            motion.vertices.push_back(vertex);
    }
    motion.length = static_cast<double>(path_length(motion.path));
    return motion;
}

std::optional<MotionPoint> motion_at(SmilFunction const& function, double percent, unsigned repeat)
{
    if (!function.timing_valid || function.mode == SmilFunction::Mode::None)
        return std::nullopt;
    std::optional<MotionPath> const motion = motion_path(function);
    if (!motion)
        return std::nullopt;
    using CalcMode = SmilFunction::CalcMode;
    // How far along the path: by the key points when there are any; at an
    // even pace over the whole of it when paced; else from vertex to vertex
    // in equal times, or the times the key times give.
    double distance = 0;
    std::optional<Point> exact; // a vertex itself, where the motion stands on one
    SmilFunction timing;
    timing.mode = SmilFunction::Mode::Values;
    timing.calc_mode = function.calc_mode;
    timing.key_times = function.key_times;
    timing.key_splines = function.key_splines;
    bool const discrete = function.calc_mode == CalcMode::Discrete;
    if (!function.key_points.empty()) {
        timing.values.resize(function.key_points.size());
        if (timing.calc_mode == CalcMode::Paced)
            timing.calc_mode = CalcMode::Linear;
        SmilSegment const segment = smil_segment(timing, percent, discrete);
        double const from = function.key_points[segment.from];
        double const to = function.key_points[segment.to];
        distance = (from + (to - from) * segment.progress) * motion->length;
    } else if (function.calc_mode == CalcMode::Paced || motion->vertices.size() < 2) {
        distance = percent * motion->length;
    } else {
        timing.values.resize(motion->vertices.size());
        if (timing.key_times.size() != timing.values.size())
            timing.key_times.clear();
        if (timing.key_splines.size() + 1 != timing.values.size())
            timing.key_splines.clear();
        SmilSegment const segment = smil_segment(timing, percent, discrete);
        double const from = motion->vertices[segment.from].distance;
        double const to = motion->vertices[segment.to].distance;
        distance = from + (to - from) * segment.progress;
        if (segment.from == segment.to || segment.progress == 0)
            exact = motion->vertices[segment.from].point;
        else if (segment.progress == 1)
            exact = motion->vertices[segment.to].point;
    }
    distance = std::clamp(distance, 0.0, motion->length);
    Point const at = exact ? *exact : point_at_length(motion->path, static_cast<float>(distance));
    MotionPoint point;
    point.x = static_cast<double>(at.x);
    point.y = static_cast<double>(at.y);
    if (function.accumulate && repeat > 0) {
        Point const end = point_at_length(motion->path, static_cast<float>(motion->length));
        point.x += static_cast<double>(end.x) * repeat;
        point.y += static_cast<double>(end.y) * repeat;
    }
    if (function.rotate == SmilFunction::Rotate::Angle) {
        point.angle = function.rotate_angle;
    } else {
        // The way the path runs there: between a point a little behind
        // and one a little ahead.
        double const step = std::max(motion->length / 1000, 0.01);
        Point const behind = point_at_length(motion->path, static_cast<float>(std::max(0.0, distance - step)));
        Point const ahead = point_at_length(motion->path, static_cast<float>(std::min(motion->length, distance + step)));
        if (ahead.x != behind.x || ahead.y != behind.y)
            point.angle = std::atan2(static_cast<double>(ahead.y - behind.y), static_cast<double>(ahead.x - behind.x)) * 180.0 / 3.14159265358979323846;
        if (function.rotate == SmilFunction::Rotate::AutoReverse)
            point.angle += 180;
    }
    return point;
}

}

// --- The timeline ------------------------------------------------------------------

bool SmilTimeline::Target::operator==(Target const& other) const
{
    if (attributes != other.attributes || reflected != other.reflected || properties.size() != other.properties.size())
        return false;
    for (std::size_t i = 0; i < properties.size(); ++i) {
        SmilSandwich const& a = properties[i];
        SmilSandwich const& b = other.properties[i];
        if (a.attribute != b.attribute || a.effects.size() != b.effects.size())
            return false;
        for (std::size_t e = 0; e < a.effects.size(); ++e) {
            if (a.effects[e].function != b.effects[e].function || a.effects[e].percent != b.effects[e].percent
                || a.effects[e].repeat != b.effects[e].repeat)
                return false;
        }
    }
    return true;
}

SmilTimeline::SmilTimeline(dom::Document& document)
    : m_document(document)
{
}

SmilTimeline::~SmilTimeline() = default;

SmilTimeline* SmilTimeline::find(dom::Document const& document)
{
    return static_cast<SmilTimeline*>(document.smil.get());
}

SmilTimeline& SmilTimeline::of(dom::Document& document)
{
    if (!document.smil)
        document.smil = std::make_unique<SmilTimeline>(document);
    return *find(document);
}

bool SmilTimeline::is_animation_element(dom::Node const& node)
{
    if (!node.is_element())
        return false;
    auto const& element = static_cast<dom::Element const&>(node);
    return element.namespace_uri() == dom::ns::svg
        && one_of(element.local_name(), { "animate", "set", "animateTransform", "animateMotion" });
}


void SmilTimeline::begin_still(dom::Document& document)
{
    if (document.has_smil_elements && !document.smil)
        of(document).start(0);
}

double SmilTimeline::clock_time(Clock const& clock, double now)
{
    return !clock.started || clock.paused ? clock.held : std::max(0.0, now - clock.reference);
}

SmilTimeline::Clock& SmilTimeline::clock_of(dom::Element const* root, double now)
{
    auto const found = m_clocks.find(root);
    if (found != m_clocks.end())
        return found->second;
    // A fragment that comes once the document's clocks run starts its own
    // then and there.
    Clock clock;
    clock.started = m_started;
    clock.reference = now;
    return m_clocks.emplace(root, clock).first->second;
}

SmilTimeline::Clock const* SmilTimeline::find_clock(dom::Element const* root) const
{
    auto const found = m_clocks.find(root);
    return found == m_clocks.end() ? nullptr : &found->second;
}

void SmilTimeline::start(double now)
{
    if (m_started)
        return;
    m_started = true;
    for (auto& [root, clock] : m_clocks) {
        clock.started = true;
        clock.reference = now - clock.held;
    }
    // The first sample is of the moment the clocks start, not of the frame
    // after it: an animation that ends within that frame has begun.
    update(now);
    m_unsampled = true;
}

bool SmilTimeline::paused(dom::Element const& svg) const
{
    Clock const* const clock = find_clock(outermost_svg(svg));
    return clock && clock->paused;
}

void SmilTimeline::pause(dom::Element const& svg, double now)
{
    Clock& clock = clock_of(outermost_svg(svg), now);
    if (clock.paused)
        return;
    clock.held = clock_time(clock, now);
    clock.paused = true;
}

void SmilTimeline::unpause(dom::Element const& svg, double now)
{
    Clock& clock = clock_of(outermost_svg(svg), now);
    if (!clock.paused)
        return;
    clock.paused = false;
    clock.reference = now - clock.held;
    m_unsampled = true;
}

double SmilTimeline::current_time(dom::Element const& svg, double now) const
{
    Clock const* const clock = find_clock(outermost_svg(svg));
    return clock ? clock_time(*clock, now) : 0.0;
}

void SmilTimeline::set_current_time(dom::Element const& svg, double seconds, double now)
{
    Clock& clock = clock_of(outermost_svg(svg), now);
    seconds = std::clamp(std::isfinite(seconds) ? seconds : 0.0, 0.0, longest);
    clock.held = seconds;
    clock.reference = now - seconds;
    clock.seek = true;
    m_unsampled = true;
    // What a script reads next is at the new time already (the events
    // come after, in their turn).
    if (clock.started)
        update(now);
}

void SmilTimeline::refresh(double now)
{
    if (m_built && m_tree_version == m_document.tree_version() && m_attribute_version == m_document.attribute_version())
        return;
    rebuild(now);
}

void SmilTimeline::rebuild(double now)
{
    m_built = true;
    m_tree_version = m_document.tree_version();
    m_attribute_version = m_document.attribute_version();
    m_unsampled = true;

    // The animation elements there are now, in tree order, and the ids.
    m_ids.clear();
    for (std::unique_ptr<Timed>& timed : m_timed)
        timed->seen = false;
    std::vector<Timed*> order;
    std::vector<std::unique_ptr<Timed>> made;
    // (`second`: under an element that fails conditional processing, or a
    // <switch>'s child that was not chosen: its animations do not run.)
    std::vector<std::pair<dom::Node const*, bool>> pending;
    pending.emplace_back(&m_document, false);
    while (!pending.empty()) {
        dom::Node const* const node = pending.back().first;
        bool blocked = pending.back().second;
        pending.pop_back();
        if (node->is_element()) {
            auto const& element = static_cast<dom::Element const&>(*node);
            if (dom::Attr const* const id = element.find_attribute("id"); id && !id->value.empty())
                m_ids.try_emplace(id->value, &element);
            if (!blocked && element.namespace_uri() == dom::ns::svg) {
                blocked = !conditions_pass(element);
                dom::Node const* const parent = element.parent();
                if (!blocked && parent && parent->is_element() && static_cast<dom::Element const&>(*parent).is_svg("switch"))
                    blocked = switch_choice(static_cast<dom::Element const&>(*parent)) != &element;
            }
            if (!blocked && is_animation_element(element)) {
                auto const known = m_by_element.find(&element);
                Timed* timed = known == m_by_element.end() ? nullptr : known->second;
                if (!timed) {
                    made.push_back(std::make_unique<Timed>());
                    timed = made.back().get();
                    timed->element = const_cast<dom::Element*>(&element);
                }
                timed->seen = true;
                order.push_back(timed);
            }
        }
        std::vector<dom::Node*> const& children = node->children();
        for (auto child = children.rbegin(); child != children.rend(); ++child)
            pending.emplace_back(*child, blocked);
    }
    // Those that went: nothing begins or ends by them any more, though the
    // times they already gave stand.
    for (std::unique_ptr<Timed>& gone : m_timed) {
        if (gone->seen)
            continue;
        for (Timed* const other : order) {
            for (std::vector<Timed::Instance>* const list : { &other->begins, &other->ends }) {
                for (Timed::Instance& instance : *list) {
                    if (instance.base == gone.get())
                        instance.base = nullptr;
                }
            }
        }
        m_by_element.erase(gone->element);
    }
    std::erase_if(m_timed, [](std::unique_ptr<Timed> const& timed) { return !timed->seen; });
    for (std::unique_ptr<Timed>& timed : made) {
        m_by_element.emplace(timed->element, timed.get());
        m_timed.push_back(std::move(timed));
    }
    for (std::size_t i = 0; i < order.size(); ++i)
        order[i]->order = i;
    std::sort(m_timed.begin(), m_timed.end(),
        [](std::unique_ptr<Timed> const& a, std::unique_ptr<Timed> const& b) { return a->order < b->order; });

    auto const by_id = [this](std::string_view id) -> dom::Element const* {
        auto const found = m_ids.find(std::string(id));
        return found == m_ids.end() ? nullptr : found->second;
    };
    std::vector<std::pair<dom::Element const*, std::string>> event_bases;
    for (std::unique_ptr<Timed>& owned : m_timed) {
        Timed& timed = *owned;
        timed.dependents.clear();
        timed.root = outermost_svg(*timed.element);
        clock_of(timed.root, now);
        timed.read_timing();
        // What it animates: the element its href names, or its parent.
        timed.target = nullptr;
        if (std::optional<std::string_view> const href = href_of(*timed.element)) {
            if (href->starts_with('#'))
                timed.target = by_id(href->substr(1));
        } else if (dom::Node const* const parent = timed.element->parent(); parent && parent->is_element()) {
            timed.target = static_cast<dom::Element const*>(parent);
        }
        timed.motion_shape = nullptr;
        SmilFunction function = read_function(*timed.element, by_id, &timed.motion_shape);
        std::string attribute = std::string(trim(text_of(*timed.element, "attributeName")));
        if (function.kind == SmilFunction::Kind::Motion)
            attribute = "transform";
        else if (function.kind == SmilFunction::Kind::Transform && attribute.empty())
            attribute = "transform";
        timed.attribute = std::move(attribute);
        timed.css_only = trim(text_of(*timed.element, "attributeType")) == "CSS";
        // The same function as before keeps its object, by which a
        // target's animations are compared from one update to the next.
        auto const same = [](SmilFunction const& a, SmilFunction const& b) {
            return a.kind == b.kind && a.mode == b.mode && a.calc_mode == b.calc_mode && a.values == b.values
                && a.key_times == b.key_times && a.key_splines == b.key_splines && a.key_points == b.key_points
                && a.timing_valid == b.timing_valid && a.additive == b.additive && a.accumulate == b.accumulate
                && a.transform_type == b.transform_type && a.path == b.path && a.rotate == b.rotate
                && a.rotate_angle == b.rotate_angle;
        };
        if (!timed.function || !same(*timed.function, function))
            timed.function = std::make_shared<SmilFunction const>(std::move(function));
    }
    // Who begins or ends by whom, and by which events.
    for (std::unique_ptr<Timed>& owned : m_timed) {
        Timed& timed = *owned;
        for (Timed::Condition& condition : timed.conditions) {
            condition.base = nullptr;
            condition.event_base = nullptr;
            dom::Element const* const named = condition.base_id.empty() ? nullptr : by_id(condition.base_id);
            if (condition.kind == Timed::Condition::Kind::Event) {
                condition.event_base = condition.base_id.empty() ? timed.target : named;
                if (condition.event_base) {
                    std::pair<dom::Element const*, std::string> base(condition.event_base, condition.name);
                    if (std::find(event_bases.begin(), event_bases.end(), base) == event_bases.end())
                        event_bases.push_back(std::move(base));
                }
                continue;
            }
            if (condition.kind == Timed::Condition::Kind::AccessKey)
                continue;
            Timed* base = nullptr;
            if (condition.base_id.empty()) {
                base = &timed;
            } else if (named) {
                auto const known = m_by_element.find(named);
                base = known == m_by_element.end() ? nullptr : known->second;
            }
            condition.base = base;
            if (base && std::find(base->dependents.begin(), base->dependents.end(), &timed) == base->dependents.end())
                base->dependents.push_back(&timed);
        }
    }
    // The intervals there already are, to whoever now waits on them.
    for (std::unique_ptr<Timed>& timed : m_timed) {
        if (timed->interval.resolved())
            notify(*timed);
    }
    m_event_bases = std::move(event_bases);
}

SmilTimeline::Timed* SmilTimeline::timed_of(dom::Element const& animation, double now)
{
    refresh(now);
    auto const found = m_by_element.find(&animation);
    return found == m_by_element.end() ? nullptr : found->second;
}

void SmilTimeline::reset(dom::Element const* root)
{
    for (std::unique_ptr<Timed>& owned : m_timed) {
        Timed& timed = *owned;
        if (timed.root != root)
            continue;
        timed.interval = {};
        timed.previous = {};
        // What the attributes say outright and what a script asked for
        // are left to begin from; the rest comes again as it happens.
        auto const given = [](Timed::Instance const& instance) {
            return instance.origin != Timed::Instance::Origin::Attribute && instance.origin != Timed::Instance::Origin::Script;
        };
        std::erase_if(timed.begins, given);
        std::erase_if(timed.ends, given);
        timed.lists_changed = true;
        timed.told_repeat = 0;
        timed.repeat_interval = 0;
    }
}

void SmilTimeline::advance(dom::Element const* root, double time, bool seeking)
{
    // An interval that comes or moves gives times to the animations that
    // wait on it, whose intervals may come or move in turn; cycles among
    // them settle or are cut off here.
    // (An iteration that begins gives times too, to "repeat(n)": the
    // animations that wait on it begin in this same update.)
    for (int round = 0; round < 8; ++round) {
        for (int pass = 0; pass < 64; ++pass) {
            bool moved = false;
            for (std::unique_ptr<Timed>& timed : m_timed) {
                if (timed->root == root)
                    moved = resolve(*timed, time, seeking, m_events) || moved;
            }
            if (!moved)
                break;
        }
        bool again = false;
        for (std::unique_ptr<Timed>& timed : m_timed) {
            if (timed->root != root)
                continue;
            settle(*timed, time, seeking, m_events);
        }
        for (std::unique_ptr<Timed>& timed : m_timed)
            again = again || (timed->root == root && timed->lists_changed);
        if (!again)
            break;
    }
}

bool SmilTimeline::wants_frame() const
{
    if (m_unsampled || !m_events.empty())
        return true;
    if (!m_built || m_tree_version != m_document.tree_version() || m_attribute_version != m_document.attribute_version())
        return true;
    if (!m_started)
        return false;
    for (std::unique_ptr<Timed> const& timed : m_timed) {
        Clock const* const clock = find_clock(timed->root);
        if (!clock || !clock->started || clock->paused)
            continue;
        if (timed->state == Timed::State::Active || timed->lists_changed)
            return true;
        // One that is known to begin.
        if (timed->interval.resolved() && timed->interval.begin > clock->last)
            return true;
    }
    return false;
}

bool SmilTimeline::update(double now)
{
    refresh(now);
    m_unsampled = false;
    for (auto& [root, clock] : m_clocks) {
        if (!clock.started)
            continue;
        double const time = clock_time(clock, now);
        bool seeking = clock.seek;
        clock.seek = false;
        if (time < clock.last) {
            reset(root);
            seeking = true;
        }
        advance(root, time, seeking);
        clock.last = time;
    }
    return sample();
}

std::vector<SmilEvent> SmilTimeline::take_events()
{
    std::vector<SmilEvent> events = std::move(m_events);
    m_events.clear();
    return events;
}

void SmilTimeline::begin_element_at(dom::Element const& animation, double offset, double now)
{
    Timed* const timed = timed_of(animation, now);
    if (!timed)
        return;
    Clock const& clock = clock_of(timed->root, now);
    double const time = clock_time(clock, now) + (std::isfinite(offset) ? offset : 0.0);
    Timed::insert(timed->begins, Timed::Instance { time, Timed::Instance::Origin::Script, nullptr, 0, 0 });
    timed->lists_changed = true;
    m_unsampled = true;
}

void SmilTimeline::end_element_at(dom::Element const& animation, double offset, double now)
{
    Timed* const timed = timed_of(animation, now);
    if (!timed)
        return;
    Clock const& clock = clock_of(timed->root, now);
    double const at = clock_time(clock, now);
    // Like an event that ends it (SMIL 3.0 §5.4.5, "Event sensitivity"):
    // only an animation that is running is ended.
    if (!timed->interval.resolved() || timed->interval.begin > at || at >= timed->interval.end)
        return;
    double const time = at + (std::isfinite(offset) ? offset : 0.0);
    Timed::insert(timed->ends, Timed::Instance { time, Timed::Instance::Origin::Script, nullptr, 0, 0 });
    // An end given by script ends the interval even with no end attribute.
    timed->has_end = true;
    timed->lists_changed = true;
    m_unsampled = true;
}

std::optional<double> SmilTimeline::start_time(dom::Element const& animation, double now)
{
    Timed const* const timed = timed_of(animation, now);
    if (!timed || !timed->interval.resolved())
        return std::nullopt;
    // The current interval: the one running, or the next to; one that has
    // ended with none after it is not current.
    Clock const* const clock = find_clock(timed->root);
    if (clock && clock->started && clock_time(*clock, now) >= timed->interval.end)
        return std::nullopt;
    return timed->interval.begin;
}

std::optional<double> SmilTimeline::simple_duration(dom::Element const& animation)
{
    auto const found = m_by_element.find(&animation);
    if (found == m_by_element.end()) {
        // Not met yet: what its attribute says.
        std::optional<double> const clock = parse_clock_value(text_of(animation, "dur"));
        return clock && *clock > 0 ? clock : std::nullopt;
    }
    return is_finite(found->second->dur) ? std::optional<double>(found->second->dur) : std::nullopt;
}

double SmilTimeline::element_time(dom::Element const& animation, double now) const
{
    Clock const* const clock = find_clock(outermost_svg(animation));
    return clock ? clock_time(*clock, now) : 0.0;
}

dom::Element const* SmilTimeline::target_of(dom::Element const& animation)
{
    auto const found = m_by_element.find(&animation);
    if (found != m_by_element.end())
        return found->second->target;
    dom::Node const* const parent = animation.parent();
    return parent && parent->is_element() ? static_cast<dom::Element const*>(parent) : nullptr;
}

bool SmilTimeline::waits_for(std::string_view type, double now)
{
    refresh(now);
    return std::any_of(m_event_bases.begin(), m_event_bases.end(), [&](auto const& base) { return base.second == type; });
}

void SmilTimeline::event_fired(dom::Element const& base, std::string_view type, double now)
{
    refresh(now);
    for (std::unique_ptr<Timed>& owned : m_timed) {
        Timed& timed = *owned;
        Clock const* const clock = find_clock(timed.root);
        if (!clock)
            continue;
        // (Before the clocks start, at the time they will start from.)
        double const time = clock_time(*clock, now);
        bool const active = timed.interval.resolved() && timed.interval.begin <= time && time < timed.interval.end;
        for (Timed::Condition const& condition : timed.conditions) {
            if (condition.kind != Timed::Condition::Kind::Event || condition.event_base != &base || condition.name != type)
                continue;
            // SMIL 3.0 §5.4.5, "Event sensitivity": an event begins an
            // animation that is not running or may restart, and ends one
            // that is running.
            if (condition.for_begin) {
                if (active && timed.restart != Timed::Restart::Always)
                    continue;
                if (!active && timed.restart == Timed::Restart::Never && timed.previous.resolved())
                    continue;
                Timed::insert(timed.begins, Timed::Instance { time + condition.offset, Timed::Instance::Origin::Event, nullptr, 0, 0 });
            } else {
                if (!active)
                    continue;
                Timed::insert(timed.ends, Timed::Instance { time + condition.offset, Timed::Instance::Origin::Event, nullptr, 0, 0 });
            }
            timed.lists_changed = true;
            m_unsampled = true;
        }
    }
}

std::vector<SmilSandwich> const* SmilTimeline::property_sandwiches(dom::Element const& target) const
{
    auto const found = m_targets.find(&target);
    return found == m_targets.end() || found->second.properties.empty() ? nullptr : &found->second.properties;
}

std::string const* SmilTimeline::animated_class(dom::Element const& element) const
{
    if (m_targets.empty())
        return nullptr;
    auto const found = m_targets.find(&element);
    if (found == m_targets.end())
        return nullptr;
    for (auto const& [attribute, value] : found->second.attributes) {
        if (attribute == "class")
            return &value;
    }
    return nullptr;
}

std::optional<std::string_view> SmilTimeline::animated_value(dom::Element const& target, std::string_view name) const
{
    auto const found = m_targets.find(&target);
    if (found == m_targets.end())
        return std::nullopt;
    for (std::vector<std::pair<std::string, std::string>> const* const list : { &found->second.attributes, &found->second.reflected }) {
        for (auto const& [attribute, value] : *list) {
            if (attribute == name)
                return std::string_view(value);
        }
    }
    return std::nullopt;
}

std::optional<std::string_view> SmilTimeline::animated_attribute(dom::Element const& target, std::string_view name) const
{
    auto const found = m_targets.find(&target);
    if (found == m_targets.end())
        return std::nullopt;
    for (auto const& [attribute, value] : found->second.attributes) {
        if (attribute == name)
            return std::string_view(value);
    }
    return std::nullopt;
}

bool SmilTimeline::sample()
{
    // The animations at work, lowest priority first: by when the interval
    // each is in began, then by the tree (SMIL Animation §3.5).
    std::vector<Timed*> working;
    for (std::unique_ptr<Timed>& timed : m_timed) {
        if (timed->state == Timed::State::Inactive || !timed->target || !timed->function)
            continue;
        if (timed->function->mode == SmilFunction::Mode::None || !timed->function->timing_valid || timed->attribute.empty())
            continue;
        working.push_back(timed.get());
    }
    std::stable_sort(working.begin(), working.end(),
        [](Timed const* a, Timed const* b) { return a->sampled_begin < b->sampled_begin; });

    std::unordered_map<dom::Element const*, Target> targets;
    // The sandwiches combined here, by target, in the order first met; a
    // target's motions apart.
    struct Combined {
        dom::Element const* target;
        std::vector<SmilSandwich> attributes;
        std::vector<SmilSandwich> reflected;
        std::vector<SmilEffect> motions;
    };
    std::vector<Combined> combined;
    auto const combined_of = [&](dom::Element const* target) -> Combined& {
        for (Combined& held : combined) {
            if (held.target == target)
                return held;
        }
        combined.push_back(Combined { target, {}, {}, {} });
        return combined.back();
    };
    auto const sandwich_in = [](std::vector<SmilSandwich>& list, std::string const& attribute) -> SmilSandwich& {
        for (SmilSandwich& held : list) {
            if (held.attribute == attribute)
                return held;
        }
        list.push_back(SmilSandwich { attribute, {} });
        return list.back();
    };
    for (Timed* const timed : working) {
        SmilFunction const& function = *timed->function;
        SmilEffect effect { timed->function, timed->percent, timed->repeat, timed->element };
        if (function.kind == SmilFunction::Kind::Motion) {
            combined_of(timed->target).motions.push_back(std::move(effect));
            continue;
        }
        if (function.kind == SmilFunction::Kind::Transform) {
            if (!one_of(timed->attribute, { "transform", "gradientTransform", "patternTransform" }))
                continue;
            sandwich_in(combined_of(timed->target).attributes, timed->attribute).effects.push_back(std::move(effect));
            continue;
        }
        if (css::svg_presentation_attribute(*timed->target, timed->attribute)) {
            // (A geometry property is an attribute of the SVG DOM too.)
            if (one_of(timed->attribute, { "x", "y", "width", "height", "cx", "cy", "r", "rx", "ry" }))
                sandwich_in(combined_of(timed->target).reflected, timed->attribute).effects.push_back(effect);
            sandwich_in(targets[timed->target].properties, timed->attribute).effects.push_back(std::move(effect));
            continue;
        }
        // Only <animateTransform> animates a list of transforms; and an
        // animation that asks for a property animates no attribute.
        if (timed->css_only || attribute_type(*timed->target, timed->attribute) == AttributeType::Transform)
            continue;
        sandwich_in(combined_of(timed->target).attributes, timed->attribute).effects.push_back(std::move(effect));
    }
    for (Combined const& held : combined) {
        Target& target = targets[held.target];
        for (SmilSandwich const& sandwich : held.attributes) {
            AttributeOperations operations(*held.target, sandwich.attribute, length_context);
            std::optional<AttributeValue> const value = compose(sandwich, operations.base(), operations);
            if (value)
                target.attributes.emplace_back(sandwich.attribute, operations.text(*value));
        }
        for (SmilSandwich const& sandwich : held.reflected) {
            AttributeOperations operations(*held.target, sandwich.attribute, length_context);
            std::optional<AttributeValue> const value = compose(sandwich, operations.base(), operations);
            if (value)
                target.reflected.emplace_back(sandwich.attribute, operations.text(*value));
        }
    }
    // A shape as this sample's animations have it, for a motion along it.
    AttributeOf const animated = [&](dom::Element const& element, std::string_view name) {
        if (auto const found = targets.find(&element); found != targets.end()) {
            for (auto const& [attribute, value] : found->second.attributes) {
                if (attribute == name)
                    return value;
            }
        }
        return text_of(element, name);
    };
    for (Combined const& held : combined) {
        Target& target = targets[held.target];
        // The motion goes in front of the target's transforms: it moves
        // the target with whatever they make of it.
        std::string motion;
        for (SmilEffect const& effect : held.motions) {
            SmilFunction along = *effect.function;
            if (auto const timed = m_by_element.find(effect.animation); timed != m_by_element.end() && timed->second->motion_shape)
                along.path = shape_path(*timed->second->motion_shape, animated);
            std::optional<MotionPoint> const point = motion_at(along, effect.percent, effect.repeat);
            if (!point)
                continue;
            if (!along.additive)
                motion.clear();
            if (!motion.empty())
                motion += ' ';
            motion += "translate(" + number_text(point->x) + " " + number_text(point->y) + ")";
            if (point->angle != 0)
                motion += " rotate(" + number_text(point->angle) + ")";
        }
        if (motion.empty())
            continue;
        auto const transform = std::find_if(target.attributes.begin(), target.attributes.end(),
            [](std::pair<std::string, std::string> const& attribute) { return attribute.first == "transform"; });
        if (transform != target.attributes.end()) {
            transform->second = motion + " " + transform->second;
        } else {
            std::string const written = text_of(*held.target, "transform");
            target.attributes.emplace_back("transform", written.empty() ? motion : motion + " " + written);
        }
    }
    std::erase_if(targets, [](auto const& entry) {
        return entry.second.properties.empty() && entry.second.attributes.empty() && entry.second.reflected.empty();
    });

    // What changed is drawn again: a target whose animations moved, came or went.
    bool changed = false;
    auto const mark = [&](dom::Element const* target) {
        const_cast<dom::Element*>(target)->mark_style_self();
        changed = true;
    };
    auto const class_of = [](Target const* target) -> std::string const* {
        if (target) {
            for (auto const& [attribute, value] : target->attributes) {
                if (attribute == "class")
                    return &value;
            }
        }
        return nullptr;
    };
    bool classes_changed = false;
    auto const compare_classes = [&](Target const* before, Target const* after) {
        std::string const* const a = class_of(before);
        std::string const* const b = class_of(after);
        classes_changed = classes_changed || (a == nullptr) != (b == nullptr) || (a && *a != *b);
    };
    for (auto const& [target, now] : targets) {
        auto const before = m_targets.find(target);
        compare_classes(before == m_targets.end() ? nullptr : &before->second, &now);
        if (before == m_targets.end() || !(before->second == now))
            mark(target);
    }
    for (auto const& [target, before] : m_targets) {
        if (!targets.contains(target)) {
            compare_classes(&before, nullptr);
            mark(target);
        }
    }
    m_targets = std::move(targets);
    // A class that an animation changed: any rule may match differently now.
    if (classes_changed)
        m_document.mark_style_everything();
    return changed;
}

}
