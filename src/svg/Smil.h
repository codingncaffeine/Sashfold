#pragma once

// SMIL animation for SVG: <animate>, <set>, <animateTransform> and
// <animateMotion> (SVG Animations Level 2, which stands on the timing and
// animation modules of SMIL 3.0).
//
// Two halves. The timing half decides, for a time on the document's
// animation clock, which animation elements are active or frozen and how
// far each is through its simple duration: the begin and end lists
// (offsets, other animations' begins and ends, events, repeats), the
// intervals they give (SMIL 3.0 §5.4.5), restart, repeat, min and max, and
// the begin, end and repeat events. The value half says what an animation
// function comes to at that point — which two of its values it is between
// and how far — and combines the animations on one attribute, lowest
// priority first, into the value drawn (the "animation sandwich", §3.5 of
// SMIL Animation).
//
// Nothing here knows what a value is. A target attribute that is a CSS
// property is combined by the style resolver over the element's base
// style, through the typed values CSS animations use; any other attribute
// is combined in Smil.cpp from the SVG types (numbers, lengths, lists,
// transforms). Both go through `compose`, below.

#include "dom/Dom.h"
#include "svg/Raster.h"

#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sashfold::svg {

// Times are seconds. A time that is not known yet is unresolved; one that
// is known never to come is indefinite; both compare after every real time.
namespace smil_time {
    inline constexpr double indefinite = std::numeric_limits<double>::max();
    inline constexpr double unresolved = std::numeric_limits<double>::infinity();
    inline constexpr double earliest = -std::numeric_limits<double>::infinity();
    constexpr bool is_finite(double time) { return time < indefinite && time > earliest; }
}

// A clock value (SMIL 3.0 §5.4.1): "02:30:03", "02:33.5", "3.2h", "45min",
// "30s", "5ms", "12.467"; nullopt for anything else.
std::optional<double> parse_clock_value(std::string_view text);

// How an animation element says its values.
struct SmilFunction {
    enum class Kind : std::uint8_t { Animate, Set, Transform, Motion };
    enum class Mode : std::uint8_t {
        None, // nothing it can animate with
        Values,
        FromTo,
        FromBy,
        To,
        By,
        Path, // <animateMotion> along its path or its <mpath>'s
    };
    enum class CalcMode : std::uint8_t { Discrete, Linear, Paced, Spline };
    Kind kind = Kind::Animate;
    Mode mode = Mode::None;
    CalcMode calc_mode = CalcMode::Linear;
    // The values in order: the `values` list, or from and to, or from and
    // by, or the one of a to- or by-animation or of a <set>.
    std::vector<std::string> values;
    // As written, checked against the values and the mode when read: empty
    // when absent, `timing_valid` false when present and wrong, which
    // leaves the animation without effect.
    std::vector<double> key_times;
    std::vector<std::array<double, 4>> key_splines;
    std::vector<double> key_points; // <animateMotion>
    bool timing_valid = true;
    bool additive = false;
    bool accumulate = false;
    // <animateTransform>: translate, scale, rotate, skewX or skewY.
    std::string transform_type;
    // <animateMotion>: the path (its own, or its <mpath>'s), and rotate.
    std::string path;
    enum class Rotate : std::uint8_t { Angle, Auto, AutoReverse };
    Rotate rotate = Rotate::Angle;
    double rotate_angle = 0;
};

// Where a function stands at one point of its simple duration: between
// which two of its values, and how far (already eased by its key splines).
struct SmilSegment {
    std::size_t from = 0;
    std::size_t to = 0;
    double progress = 0;
};

// `percent` is how far through the simple duration, 0 to 1. `discrete`
// asks for the function as its values do not interpolate: one value at a
// time. `distance`, for calcMode paced, is how far one value is from the
// next (null where the values have no distance: the pace is then even).
// `past_half`: a from-to pair taken one at a time changes at the half; a
// kind of value that never interpolates (a keyword, a boolean) changes only
// once the half is passed, as the engines have it.
SmilSegment smil_segment(SmilFunction const& function, double percent, bool discrete,
    std::vector<double> const* distances = nullptr, bool past_half = false);

// One animation's part in a target's attribute at the current time.
struct SmilEffect {
    std::shared_ptr<SmilFunction const> function;
    double percent = 0; // through the simple duration
    unsigned repeat = 0; // the iterations before this one
    dom::Element const* animation = nullptr;
};

// The animations on one attribute of one target, lowest priority first.
struct SmilSandwich {
    std::string attribute;
    std::vector<SmilEffect> effects;
};

// What the value half needs of a kind of value to combine a sandwich.
//   Value                                       a value of the kind
//   void enter(SmilFunction const&)             the animation whose values come next
//   bool interpolates()                         whether values of the kind ever interpolate
//   optional<Value> parse(string_view)          a written value; nullopt when it is not one
//   optional<Value> interpolate(a, b, p)        nullopt when the two do not interpolate
//   optional<Value> accumulate(a, b, count)     a + b × count, part by part; nullopt when the
//                                               kind does not add
//   optional<Value> add(under, value)           the value on top of what lies under it (a
//                                               transform after the transforms under it)
//   optional<double> distance(a, b)             for paced timing; nullopt when it has none
//
// The value a sandwich comes to over `underlying` (the attribute's base
// value, when it has one that is a value of the kind): nullopt when no
// animation in it has an effect.
template <typename Operations>
std::optional<typename Operations::Value> compose(SmilSandwich const& sandwich,
    std::optional<typename Operations::Value> underlying, Operations& operations)
{
    using Value = typename Operations::Value;
    using Mode = SmilFunction::Mode;
    bool animated = false;
    for (SmilEffect const& effect : sandwich.effects) {
        SmilFunction const& function = *effect.function;
        if (function.mode == Mode::None || function.mode == Mode::Path || !function.timing_valid)
            continue;
        operations.enter(function);
        // Every value has to be one, or the animation is in error and has
        // no effect at all.
        std::vector<Value> values;
        values.reserve(function.values.size());
        for (std::string const& written : function.values) {
            std::optional<Value> value = operations.parse(written);
            if (!value)
                break;
            values.push_back(std::move(*value));
        }
        if (values.size() != function.values.size() || values.empty())
            continue;
        std::optional<Value> result;
        if (function.kind == SmilFunction::Kind::Set) {
            result = values.back();
        } else if (function.mode == Mode::To) {
            // From what lies under it to its value; it neither adds nor
            // accumulates. With nothing under it, or nothing that meets
            // its value, it is its value.
            bool const discrete = function.calc_mode == SmilFunction::CalcMode::Discrete;
            if (underlying && !discrete)
                result = operations.interpolate(*underlying, values[0], smil_segment(function, effect.percent, false).progress);
            // Taken one at a time — by its calcMode, or because the two do
            // not meet — what lies under it comes first and its value
            // after: at the half, or when its key times say.
            if (!result && underlying && smil_segment(function, effect.percent, true, nullptr, !discrete && !operations.interpolates()).from == 0)
                result = underlying;
            if (!result)
                result = values[0];
        } else if (function.mode == Mode::By) {
            // What lies under it and its amount, as far as it has come;
            // each finished iteration adds the whole amount when it
            // accumulates. A kind that does not add has no by-animation.
            if (!underlying)
                continue;
            double const count = smil_segment(function, effect.percent, false).progress
                + (function.accumulate ? static_cast<double>(effect.repeat) : 0.0);
            std::optional<Value> const amount = operations.accumulate(values[0], values[0], count - 1);
            if (amount)
                result = operations.add(*underlying, *amount);
            if (!result)
                continue;
        } else {
            if (function.mode == Mode::FromBy) {
                std::optional<Value> to = operations.accumulate(values[0], values[1], 1);
                if (!to)
                    continue; // a kind that does not add has no from-by-animation
                values[1] = std::move(*to);
            }
            bool discrete = function.calc_mode == SmilFunction::CalcMode::Discrete;
            std::vector<double> distances;
            if (!discrete && function.calc_mode == SmilFunction::CalcMode::Paced) {
                for (std::size_t i = 0; i + 1 < values.size(); ++i) {
                    std::optional<double> const distance = operations.distance(values[i], values[i + 1]);
                    if (!distance) {
                        distances.clear();
                        break;
                    }
                    distances.push_back(*distance);
                }
            }
            if (!discrete) {
                SmilSegment const segment
                    = smil_segment(function, effect.percent, false, distances.empty() ? nullptr : &distances);
                result = segment.from == segment.to
                    ? std::optional<Value>(values[segment.from])
                    : operations.interpolate(values[segment.from], values[segment.to], segment.progress);
                // Values that do not interpolate are taken one at a time.
                discrete = !result;
            }
            if (discrete) {
                bool const by_kind = function.calc_mode != SmilFunction::CalcMode::Discrete && !operations.interpolates();
                result = values[smil_segment(function, effect.percent, true, nullptr, by_kind).from];
            }
            if (function.accumulate && effect.repeat > 0) {
                if (std::optional<Value> more = operations.accumulate(*result, values.back(), static_cast<double>(effect.repeat)))
                    result = std::move(more);
            }
            if (function.additive && underlying) {
                if (std::optional<Value> sum = operations.add(*underlying, *result))
                    result = std::move(sum);
            }
        }
        underlying = std::move(result);
        animated = true;
    }
    return animated ? underlying : std::nullopt;
}

struct SmilEvent {
    enum class Kind : std::uint8_t { Begin, End, Repeat };
    dom::Element* target = nullptr; // the animation element
    Kind kind = Kind::Begin;
    int detail = 0; // a repeat's iteration
};

// A document's animation elements and their clocks. Each outermost <svg>
// keeps a clock of its own (SVG 2's pauseAnimations and setCurrentTime are
// its); every one starts when the document has loaded, one that comes
// later when it comes.
class SmilTimeline final : public dom::DocumentSmilBase {
public:
    explicit SmilTimeline(dom::Document& document);
    ~SmilTimeline() override;
    SmilTimeline(SmilTimeline const&) = delete;
    SmilTimeline& operator=(SmilTimeline const&) = delete;

    std::string const* animated_class(dom::Element const& element) const override;

    static SmilTimeline* find(dom::Document const& document);
    static SmilTimeline& of(dom::Document& document);
    // Whether a node is one of the four animation elements.
    static bool is_animation_element(dom::Node const& node);
    // A document no script runs in and no clock moves, with animation
    // elements in it: its animations as they stand at its beginning.
    static void begin_still(dom::Document& document);

    // The clocks. `now` is the host's clock in seconds, the same one every
    // call is given.
    void start(double now);
    bool started() const { return m_started; }
    bool paused(dom::Element const& svg) const;
    void pause(dom::Element const& svg, double now);
    void unpause(dom::Element const& svg, double now);
    double current_time(dom::Element const& svg, double now) const;
    void set_current_time(dom::Element const& svg, double seconds, double now);

    // Whether a frame is wanted: something is running, or is known to
    // begin. `update` brings every animation to `now`; true when what is
    // drawn may have changed. The targets whose animated values changed
    // are marked for restyling by it.
    bool wants_frame() const;
    bool update(double now);
    // The begin, end and repeat events the updates since came to, in order.
    std::vector<SmilEvent> take_events();

    // Script's timing calls on an animation element (SVG Animations §2.13).
    void begin_element_at(dom::Element const& animation, double offset, double now);
    void end_element_at(dom::Element const& animation, double offset, double now);
    // nullopt where the specification has the call throw: no current interval.
    std::optional<double> start_time(dom::Element const& animation, double now);
    std::optional<double> simple_duration(dom::Element const& animation);
    double element_time(dom::Element const& animation, double now) const;
    dom::Element const* target_of(dom::Element const& animation);

    // Event timing ("begin='circle.click'"). The elements and event types
    // some animation waits on, for the host to listen to; it says when one
    // of them has fired. The version moves when the set changes.
    // Whether any animation waits on an event of the type at all.
    bool waits_for(std::string_view type, double now);
    void event_fired(dom::Element const& base, std::string_view type, double now);

    // What the animations come to. An attribute that is a CSS property on
    // its target is left to the style resolver: its sandwich. Any other is
    // combined here: the animated attribute as it would be written.
    bool animates(dom::Element const& target) const { return m_targets.contains(&target); }
    std::vector<SmilSandwich> const* property_sandwiches(dom::Element const& target) const;
    std::optional<std::string_view> animated_attribute(dom::Element const& target, std::string_view name) const;
    // The same for script (an animVal): besides those, a geometry property
    // that is also an attribute of the SVG DOM (a rect's width) as the
    // SVG types make it, in the unit of the value it is nearer to.
    std::optional<std::string_view> animated_value(dom::Element const& target, std::string_view name) const;
    // (<animateMotion> moves its target through the target's `transform`:
    // the motion in front of the transforms written or animated there.)

    // What a length in an attribute needs to become user units: the font
    // size and x-height of the target and the viewport a percentage is of.
    // Whoever holds the computed styles answers; set once.
    struct LengthContext {
        double font_size = 16;
        double x_height = 8;
        double viewport_width = 0;
        double viewport_height = 0;
    };
    std::function<LengthContext(dom::Element const& target)> length_context;

    struct Timed;

private:
    struct Clock {
        bool started = false;
        bool paused = false;
        bool seek = false; // set to a time by script since the last update
        double reference = 0; // the host time the clock read zero at, while it runs
        double held = 0; // what it reads while paused, or before it starts
        double last = 0; // what it read at the last update
    };
    struct Target {
        std::vector<SmilSandwich> properties;
        std::vector<std::pair<std::string, std::string>> attributes;
        std::vector<std::pair<std::string, std::string>> reflected;
        bool operator==(Target const&) const;
    };

    void refresh(double now);
    void rebuild(double now);
    Clock& clock_of(dom::Element const* root, double now);
    Clock const* find_clock(dom::Element const* root) const;
    static double clock_time(Clock const& clock, double now);
    Timed* timed_of(dom::Element const& animation, double now);
    void advance(dom::Element const* root, double time, bool seeking);
    void reset(dom::Element const* root);
    bool sample();

    dom::Document& m_document;
    bool m_built = false;
    std::uint64_t m_tree_version = 0;
    std::uint64_t m_attribute_version = 0;
    bool m_started = false;
    bool m_unsampled = true; // something changed that the next update has to draw
    std::vector<std::unique_ptr<Timed>> m_timed; // in tree order
    std::unordered_map<dom::Element const*, Timed*> m_by_element;
    std::unordered_map<std::string, dom::Element const*> m_ids; // the first element of each id, in tree order
    std::unordered_map<dom::Element const*, Clock> m_clocks; // by outermost <svg>; null for none
    std::unordered_map<dom::Element const*, Target> m_targets;
    std::vector<SmilEvent> m_events;
    std::vector<std::pair<dom::Element const*, std::string>> m_event_bases;
};

}
