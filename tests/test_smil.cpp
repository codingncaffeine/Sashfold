#include "Test.h"

#include "css/StyleResolver.h"
#include "dom/Dom.h"
#include "html/TreeBuilder.h"
#include "svg/Smil.h"

#include <cmath>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// SMIL animation: clock values, the animation function, the intervals the
// begin and end lists give, the events, the sandwich, and what the
// animations make of attributes and of properties.

using namespace sashfold;

namespace {

struct Scene {
    std::unique_ptr<dom::Document> document;
    svg::SmilTimeline* timeline = nullptr;

    explicit Scene(std::string_view markup)
        : document(html::parse_document("<!DOCTYPE html><body><svg id=root width=200 height=200>" + std::string(markup) + "</svg>"))
        , timeline(&svg::SmilTimeline::of(*document))
    {
    }

    dom::Element* by_id(std::string_view id) const
    {
        dom::Element* found = nullptr;
        std::function<void(dom::Node&)> const look = [&](dom::Node& node) {
            if (found)
                return;
            if (node.is_element()) {
                auto& element = static_cast<dom::Element&>(node);
                dom::Attr const* const attribute = element.find_attribute("id");
                if (attribute && attribute->value == id)
                    found = &element;
            }
            for (dom::Node* child : node.children())
                look(*child);
        };
        look(*document);
        return found;
    }

    // The animated attribute, or "-" when nothing animates it.
    std::string animated(std::string_view id, std::string_view name) const
    {
        dom::Element const* const element = by_id(id);
        std::optional<std::string_view> const value = element ? timeline->animated_value(*element, name) : std::nullopt;
        return value ? std::string(*value) : "-";
    }

    // The events since the last asking, as "begin:a end:b repeat2:c".
    std::string events() const
    {
        std::string out;
        for (svg::SmilEvent const& event : timeline->take_events()) {
            dom::Attr const* const id = event.target->find_attribute("id");
            if (!out.empty())
                out += ' ';
            out += event.kind == svg::SmilEvent::Kind::Begin ? "begin"
                : event.kind == svg::SmilEvent::Kind::End    ? "end"
                                                             : "repeat" + std::to_string(event.detail);
            out += ":" + (id ? id->value : std::string("?"));
        }
        return out;
    }

    void set(std::string_view id, std::string_view name, std::string_view value) const
    {
        dom::Element* const element = by_id(id);
        for (dom::Attr& attribute : element->attributes()) {
            if (attribute.local_name == name) {
                attribute.value = std::string(value);
                return;
            }
        }
        dom::Attr attribute;
        attribute.local_name = std::string(name);
        attribute.value = std::string(value);
        element->attributes().push_back(std::move(attribute));
    }
};

// Numbers as a kind of value, for the sandwich on its own.
struct Numbers {
    using Value = double;
    bool mixes = true;
    void enter(svg::SmilFunction const&) { }
    bool interpolates() const { return mixes; }
    std::optional<double> parse(std::string_view text) const
    {
        if (text.empty() || text == "bad")
            return std::nullopt;
        return std::stod(std::string(text));
    }
    std::optional<double> interpolate(double a, double b, double p) const
    {
        return mixes ? std::optional<double>(a + (b - a) * p) : std::nullopt;
    }
    std::optional<double> accumulate(double a, double b, double count) const
    {
        return mixes ? std::optional<double>(a + b * count) : std::nullopt;
    }
    std::optional<double> add(double under, double value) const
    {
        return mixes ? std::optional<double>(under + value) : std::nullopt;
    }
    std::optional<double> distance(double a, double b) const { return std::abs(a - b); }
};

svg::SmilSandwich sandwich_of(std::vector<svg::SmilEffect> effects)
{
    svg::SmilSandwich sandwich;
    sandwich.attribute = "x";
    sandwich.effects = std::move(effects);
    return sandwich;
}

std::shared_ptr<svg::SmilFunction const> function_of(svg::SmilFunction::Mode mode, std::vector<std::string> values,
    std::function<void(svg::SmilFunction&)> const& more = {})
{
    svg::SmilFunction function;
    function.mode = mode;
    function.values = std::move(values);
    if (more)
        more(function);
    return std::make_shared<svg::SmilFunction const>(std::move(function));
}

void test_clock_values()
{
    using svg::parse_clock_value;
    CHECK_EQ(parse_clock_value("02:30:03").value_or(-1), 9003.0);
    CHECK_EQ(parse_clock_value("50:00:10.25").value_or(-1), 180010.25);
    CHECK_EQ(parse_clock_value("02:33").value_or(-1), 153.0);
    CHECK_EQ(parse_clock_value("00:10.5").value_or(-1), 10.5);
    CHECK_EQ(parse_clock_value("3.2h").value_or(-1), 11520.0);
    CHECK_EQ(parse_clock_value("45min").value_or(-1), 2700.0);
    CHECK_EQ(parse_clock_value("30s").value_or(-1), 30.0);
    CHECK_EQ(parse_clock_value("5ms").value_or(-1), 0.005);
    CHECK_EQ(parse_clock_value(" 12.467 ").value_or(-1), 12.467);
    CHECK_EQ(parse_clock_value("101:00:01").value_or(-1), 363601.0);
    // Minutes and seconds are two digits up to 59; a fraction has digits.
    for (std::string_view const wrong : { "01:99:01", "99:01", "01:30:99", "30:99", "00:59:59.", "00:59:9.9", "00:59:.9",
             "00:59:009", ":30:01", "01::01", "5:30", "", "s", "1.", "1 s", "-1s", "1m" })
        CHECK(!parse_clock_value(wrong));
}

void test_segments()
{
    using Mode = svg::SmilFunction::Mode;
    using CalcMode = svg::SmilFunction::CalcMode;
    svg::SmilFunction three;
    three.mode = Mode::Values;
    three.values = { "a", "b", "c" };
    // Evenly between the values; the last one at the end.
    svg::SmilSegment segment = svg::smil_segment(three, 0.25, false);
    CHECK(segment.from == 0 && segment.to == 1 && segment.progress == 0.5);
    segment = svg::smil_segment(three, 1.0, false);
    CHECK(segment.from == 1 && segment.to == 2 && segment.progress == 1.0);
    // One at a time: each for a third.
    CHECK_EQ(svg::smil_segment(three, 0.33, true).from, std::size_t { 0 });
    CHECK_EQ(svg::smil_segment(three, 0.34, true).from, std::size_t { 1 });
    CHECK_EQ(svg::smil_segment(three, 1.0, true).from, std::size_t { 2 });
    // Key times say when each value is reached.
    three.key_times = { 0, 0.8, 1 };
    segment = svg::smil_segment(three, 0.4, false);
    CHECK(segment.from == 0 && segment.to == 1 && segment.progress == 0.5);
    segment = svg::smil_segment(three, 0.9, false);
    CHECK(segment.from == 1 && segment.to == 2 && std::abs(segment.progress - 0.5) < 1e-9);
    CHECK_EQ(svg::smil_segment(three, 0.79, true).from, std::size_t { 0 });
    CHECK_EQ(svg::smil_segment(three, 0.8, true).from, std::size_t { 1 });
    // A key spline eases the way between two values: ease-in is behind
    // the even pace at the half.
    svg::SmilFunction eased;
    eased.mode = Mode::FromTo;
    eased.values = { "a", "b" };
    eased.calc_mode = CalcMode::Spline;
    eased.key_splines = { { 0.42, 0, 1, 1 } };
    segment = svg::smil_segment(eased, 0.5, false);
    CHECK(segment.progress > 0.2 && segment.progress < 0.45);
    // A linear spline is the even pace.
    eased.key_splines = { { 0, 0, 1, 1 } };
    CHECK(std::abs(svg::smil_segment(eased, 0.3, false).progress - 0.3) < 1e-6);
    // Paced: by how far apart the values are.
    svg::SmilFunction paced = three;
    paced.key_times.clear();
    paced.calc_mode = CalcMode::Paced;
    std::vector<double> const distances { 10, 30 };
    segment = svg::smil_segment(paced, 0.25, false, &distances);
    CHECK(segment.from == 0 && segment.to == 1 && segment.progress == 1.0);
    segment = svg::smil_segment(paced, 0.625, false, &distances);
    CHECK(segment.from == 1 && segment.to == 2 && std::abs(segment.progress - 0.5) < 1e-9);
    // From one value to another, one at a time: the second from the half
    // on; a kind that never interpolates changes only past it.
    svg::SmilFunction pair;
    pair.mode = Mode::FromTo;
    pair.values = { "a", "b" };
    CHECK_EQ(svg::smil_segment(pair, 0.49, true).from, std::size_t { 0 });
    CHECK_EQ(svg::smil_segment(pair, 0.5, true).from, std::size_t { 1 });
    CHECK_EQ(svg::smil_segment(pair, 0.5, true, nullptr, true).from, std::size_t { 0 });
    CHECK_EQ(svg::smil_segment(pair, 0.51, true, nullptr, true).from, std::size_t { 1 });
}

void test_sandwich()
{
    using Mode = svg::SmilFunction::Mode;
    Numbers numbers;
    auto const value = [&](std::vector<svg::SmilEffect> effects, std::optional<double> under = 10.0) {
        std::optional<double> const result = svg::compose(sandwich_of(std::move(effects)), under, numbers);
        return result ? *result : -1.0;
    };
    auto const effect = [](std::shared_ptr<svg::SmilFunction const> function, double percent, unsigned repeat = 0) {
        return svg::SmilEffect { std::move(function), percent, repeat, nullptr };
    };
    // from-to replaces what lies under it; additive adds to it.
    CHECK_EQ(value({ effect(function_of(Mode::FromTo, { "0", "100" }), 0.25) }), 25.0);
    CHECK_EQ(value({ effect(function_of(Mode::FromTo, { "0", "100" }, [](svg::SmilFunction& f) { f.additive = true; }), 0.25) }), 35.0);
    // to: from what lies under it. by: what lies under it and more.
    CHECK_EQ(value({ effect(function_of(Mode::To, { "110" }), 0.5) }), 60.0);
    CHECK_EQ(value({ effect(function_of(Mode::By, { "40" }), 0.5) }), 30.0);
    // from-by: from, and from plus by.
    CHECK_EQ(value({ effect(function_of(Mode::FromBy, { "20", "40" }), 0.5) }), 40.0);
    // values, with accumulation over the iterations: each adds the last value.
    CHECK_EQ(value({ effect(function_of(Mode::Values, { "0", "10", "20" }, [](svg::SmilFunction& f) { f.accumulate = true; }), 0.5, 2) }), 50.0);
    CHECK_EQ(value({ effect(function_of(Mode::By, { "40" }, [](svg::SmilFunction& f) { f.accumulate = true; }), 0.5, 2) }), 110.0);
    // A set is its value.
    CHECK_EQ(value({ effect(function_of(Mode::To, { "7" }, [](svg::SmilFunction& f) { f.kind = svg::SmilFunction::Kind::Set; }), 0.9) }), 7.0);
    // The later animation is on top: it replaces, or adds to what the
    // earlier one came to.
    CHECK_EQ(value({ effect(function_of(Mode::FromTo, { "0", "100" }), 0.5), effect(function_of(Mode::FromTo, { "200", "300" }), 0.5) }), 250.0);
    CHECK_EQ(value({ effect(function_of(Mode::FromTo, { "0", "100" }), 0.5), effect(function_of(Mode::By, { "8" }), 0.5) }), 54.0);
    // One value that is not a value, and the animation has no effect.
    CHECK_EQ(value({ effect(function_of(Mode::FromTo, { "0", "bad" }), 0.5) }), -1.0);
    CHECK_EQ(value({ effect(function_of(Mode::FromTo, { "0", "100" }), 0.5), effect(function_of(Mode::FromTo, { "0", "bad" }), 0.5) }), 50.0);
    // Wrong key times, and it has none either.
    CHECK_EQ(value({ effect(function_of(Mode::FromTo, { "0", "100" }, [](svg::SmilFunction& f) { f.timing_valid = false; }), 0.5) }), -1.0);
    // A kind that does not interpolate is taken one value at a time, and
    // has no by-animation.
    numbers.mixes = false;
    CHECK_EQ(value({ effect(function_of(Mode::FromTo, { "1", "2" }), 0.5) }), 1.0);
    CHECK_EQ(value({ effect(function_of(Mode::FromTo, { "1", "2" }), 0.51) }), 2.0);
    CHECK_EQ(value({ effect(function_of(Mode::Values, { "1", "2", "3" }), 0.7) }), 3.0);
    CHECK_EQ(value({ effect(function_of(Mode::To, { "5" }), 0.4) }), 10.0);
    CHECK_EQ(value({ effect(function_of(Mode::To, { "5" }), 0.6) }), 5.0);
    CHECK_EQ(value({ effect(function_of(Mode::By, { "5" }), 0.5) }), -1.0);
}

void test_intervals_and_events()
{
    // One interval, its begin and end told once, frozen after.
    {
        Scene scene("<rect id=r width=10><animate id=a attributeName=x1 from=0 to=100 begin=1s dur=2s fill=freeze /></rect>");
        scene.timeline->start(0);
        CHECK_EQ(scene.events(), "");
        CHECK_EQ(scene.animated("r", "x1"), "-");
        CHECK(scene.timeline->wants_frame()); // it is known to begin
        scene.timeline->update(1.5);
        CHECK_EQ(scene.events(), "begin:a");
        CHECK_EQ(scene.animated("r", "x1"), "25");
        scene.timeline->update(2.0);
        CHECK_EQ(scene.animated("r", "x1"), "50");
        CHECK_EQ(scene.events(), "");
        scene.timeline->update(3.5);
        CHECK_EQ(scene.events(), "end:a");
        CHECK_EQ(scene.animated("r", "x1"), "100"); // frozen on its last value
        CHECK(!scene.timeline->wants_frame());
        CHECK_EQ(scene.timeline->start_time(*scene.by_id("a"), 3.5).value_or(-1), -1.0); // no current interval
    }
    // Without fill="freeze" nothing is left; an interval passed over between
    // two updates still begins and ends.
    {
        Scene scene("<rect id=r><animate id=a attributeName=x1 from=0 to=100 begin=1s dur=10ms /></rect>");
        scene.timeline->start(0);
        scene.timeline->update(2);
        CHECK_EQ(scene.events(), "begin:a end:a");
        CHECK_EQ(scene.animated("r", "x1"), "-");
    }
    // Repeats: an event for each iteration that begins, the count kept.
    {
        Scene scene("<rect id=r><animate id=a attributeName=x1 from=0 to=10 dur=1s repeatCount=3 accumulate=sum fill=freeze /></rect>");
        scene.timeline->start(0);
        CHECK_EQ(scene.events(), "begin:a");
        scene.timeline->update(1.5);
        CHECK_EQ(scene.events(), "repeat1:a");
        CHECK_EQ(scene.animated("r", "x1"), "15");
        scene.timeline->update(2.25);
        CHECK_EQ(scene.events(), "repeat2:a");
        CHECK_EQ(scene.animated("r", "x1"), "22.5");
        scene.timeline->update(5);
        CHECK_EQ(scene.events(), "end:a");
        CHECK_EQ(scene.animated("r", "x1"), "30"); // the end of the third iteration, not the start of a fourth
    }
    // repeatDur cuts an iteration short; min holds the interval open; max ends it.
    {
        Scene scene("<rect id=r><animate id=a attributeName=x1 from=0 to=10 dur=2s repeatDur=3s fill=freeze />"
                    "<animate id=b attributeName=y1 from=0 to=10 dur=1s min=3s fill=freeze />"
                    "<animate id=c attributeName=x2 from=0 to=10 dur=10s max=2s fill=freeze /></rect>");
        scene.timeline->start(0);
        scene.timeline->update(2.5);
        CHECK_EQ(scene.events(), "begin:a begin:b begin:c repeat1:a end:c");
        CHECK_EQ(scene.animated("r", "x1"), "2.5");
        CHECK_EQ(scene.animated("r", "y1"), "10");
        CHECK_EQ(scene.animated("r", "x2"), "2");
        scene.timeline->update(4);
        CHECK_EQ(scene.events(), "end:a end:b");
        CHECK_EQ(scene.animated("r", "x1"), "5");
    }
    // A list of begins; restart="always" lets a later one cut the interval,
    // "whenNotActive" does not, "never" allows only the first.
    {
        Scene scene("<rect id=r><animate id=a attributeName=x1 from=0 to=10 begin='0;1s;5s' dur=2s />"
                    "<animate id=b attributeName=y1 from=0 to=10 begin='0;1s;5s' dur=2s restart=whenNotActive />"
                    "<animate id=c attributeName=x2 from=0 to=10 begin='0;1s;5s' dur=2s restart=never /></rect>");
        scene.timeline->start(0);
        CHECK_EQ(scene.events(), "begin:a begin:b begin:c");
        scene.timeline->update(1.5);
        CHECK_EQ(scene.events(), "end:a begin:a");
        CHECK_EQ(scene.animated("r", "x1"), "2.5");
        CHECK_EQ(scene.animated("r", "y1"), "7.5");
        scene.timeline->update(5.5);
        CHECK_EQ(scene.events(), "end:a end:b begin:a begin:b end:c");
        CHECK_EQ(scene.animated("r", "x2"), "-");
    }
    // An end list; an interval that would end before the document begins
    // is passed over for the next.
    {
        Scene scene("<rect id=r><animate id=a attributeName=x1 from=0 to=10 begin='-5s;2s' end='-1s;3s' dur=10s fill=freeze /></rect>");
        scene.timeline->start(0);
        CHECK_EQ(scene.events(), "");
        CHECK_EQ(scene.timeline->start_time(*scene.by_id("a"), 0).value_or(-1), 2.0);
        scene.timeline->update(4);
        CHECK_EQ(scene.events(), "begin:a end:a");
        CHECK_EQ(scene.animated("r", "x1"), "1");
    }
    // One animation beginning by another's end, and the other way round: a cycle that runs.
    {
        Scene scene("<rect id=r><set id=a attributeName=x1 to=100 begin='0; b.end' dur=1s />"
                    "<set id=b attributeName=y1 to=100 begin='a.end+0.5s' dur=1s /></rect>");
        scene.timeline->start(0);
        CHECK_EQ(scene.animated("r", "x1"), "100");
        scene.timeline->update(1.75);
        CHECK_EQ(scene.animated("r", "x1"), "-");
        CHECK_EQ(scene.animated("r", "y1"), "100");
        scene.timeline->update(2.75);
        CHECK_EQ(scene.animated("r", "x1"), "100");
        CHECK_EQ(scene.animated("r", "y1"), "-");
        CHECK_EQ(scene.events(), "begin:a end:a begin:b end:b begin:a");
    }
    // An iteration of one begins another, in the same update.
    {
        Scene scene("<rect id=r><animate id=a attributeName=x1 from=0 to=10 dur=1s repeatCount=3 />"
                    "<set id=b attributeName=y1 to=5 begin='a.repeat(2)' /></rect>");
        scene.timeline->start(0);
        scene.timeline->update(1.5);
        CHECK_EQ(scene.animated("r", "y1"), "-");
        scene.timeline->update(2.5);
        CHECK_EQ(scene.animated("r", "y1"), "5");
    }
    // Events: one begins an animation that is not running, and ends one that is.
    {
        Scene scene("<rect id=r><set id=a attributeName=x1 to=7 begin='r.click+1s' end='click' /></rect>");
        scene.timeline->start(0);
        CHECK(scene.timeline->waits_for("click", 0));
        CHECK(!scene.timeline->waits_for("keydown", 0));
        scene.timeline->update(1);
        scene.timeline->event_fired(*scene.by_id("r"), "click", 1); // begins it at 2; ends nothing
        scene.timeline->update(2.5);
        CHECK_EQ(scene.animated("r", "x1"), "7");
        scene.timeline->event_fired(*scene.by_id("r"), "click", 2.5); // ends it
        scene.timeline->update(2.6);
        CHECK_EQ(scene.animated("r", "x1"), "-");
        CHECK_EQ(scene.events(), "begin:a end:a");
    }
    // Script: beginElement, endElement only on one that runs.
    {
        Scene scene("<rect id=r><set id=a attributeName=x1 to=7 begin=indefinite /></rect>");
        scene.timeline->start(0);
        scene.timeline->end_element_at(*scene.by_id("a"), 0, 1); // not running: nothing to end
        scene.timeline->begin_element_at(*scene.by_id("a"), 0.5, 1);
        scene.timeline->update(1.25);
        CHECK_EQ(scene.animated("r", "x1"), "-");
        scene.timeline->update(1.75);
        CHECK_EQ(scene.animated("r", "x1"), "7");
        scene.timeline->end_element_at(*scene.by_id("a"), 0, 2);
        scene.timeline->update(2.1);
        CHECK_EQ(scene.animated("r", "x1"), "-");
    }
}

void test_clocks_and_seeking()
{
    Scene scene("<rect id=r><set id=a attributeName=x1 to=1 begin='2s;6s' dur=1s repeatCount=2 fill=freeze /></rect>");
    dom::Element const& root = *scene.by_id("root");
    // Paused and set to a time before the clocks start: they start from it.
    scene.timeline->pause(root, 0);
    scene.timeline->set_current_time(root, 2.5, 0);
    CHECK(scene.timeline->paused(root));
    scene.timeline->start(10);
    CHECK_EQ(scene.timeline->current_time(root, 25), 2.5);
    CHECK_EQ(scene.events(), "begin:a");
    // A seek tells only the difference: no repeat, and nothing for the
    // interval it passes over whole; a change of interval ends and begins.
    scene.timeline->set_current_time(root, 3.5, 30);
    CHECK_EQ(scene.events(), "");
    scene.timeline->set_current_time(root, 7.5, 30);
    CHECK_EQ(scene.events(), "end:a begin:a");
    // Back again: everything is worked out anew from the attributes.
    scene.timeline->set_current_time(root, 2.5, 30);
    CHECK_EQ(scene.events(), "end:a begin:a");
    scene.timeline->set_current_time(root, 1, 30);
    CHECK_EQ(scene.events(), "end:a");
    CHECK_EQ(scene.animated("r", "x1"), "-");
    // Running again from where it stands.
    scene.timeline->unpause(root, 100);
    scene.timeline->update(101.5);
    CHECK_EQ(scene.timeline->current_time(root, 101.5), 2.5);
    CHECK_EQ(scene.animated("r", "x1"), "1");
}

void test_attribute_values()
{
    // Numbers, lengths in the unit they share, lists, points, a viewBox.
    Scene scene("<line id=l x1=10 x2=2cm><animate attributeName=x1 from=10 to=30 dur=4s />"
                "<animate attributeName=x2 from=10px to=30px dur=4s />"
                "<animate attributeName=y1 from=100 to=1in dur=4s />"
                "<animate attributeName=y2 by=8 dur=4s /></line>"
                "<polygon id=p points='0,0 10,0 10,10'><animate attributeName=points from='0,0 10,0 10,10' to='10,10 30,0 10,30' dur=4s /></polygon>"
                "<svg id=v viewBox='0 0 100 100'><animate attributeName=viewBox to='50 50 200 200' dur=4s /></svg>"
                "<feGaussianBlur id=b stdDeviation=2><animate attributeName=stdDeviation from=2 to='10 6' dur=4s /></feGaussianBlur>"
                "<feTurbulence id=t numOctaves=1><animate attributeName=numOctaves from=1 to=4 dur=4s />"
                "<animate attributeName=stitchTiles from=stitch to=noStitch dur=4s /></feTurbulence>"
                "<text id=x x='1 2'><animate attributeName=x from='1 2' to='3 4 5' dur=4s /></text>");
    scene.timeline->start(0);
    scene.timeline->update(1);
    CHECK_EQ(scene.animated("l", "x1"), "15");
    CHECK_EQ(scene.animated("l", "x2"), "15px");
    // In different units: joined in user units, said in the unit of the
    // value it is nearer to.
    CHECK_EQ(scene.animated("l", "y1"), "99");
    CHECK_EQ(scene.animated("l", "y2"), "2");
    CHECK_EQ(scene.animated("p", "points"), "2.5,2.5 15,0 10,15");
    CHECK_EQ(scene.animated("v", "viewBox"), "12.5 12.5 125 125");
    CHECK_EQ(scene.animated("b", "stdDeviation"), "4 3");
    CHECK_EQ(scene.animated("t", "numOctaves"), "2");
    CHECK_EQ(scene.animated("t", "stitchTiles"), "stitch");
    CHECK_EQ(scene.animated("x", "x"), "1 2"); // lists of different lengths: one at a time
    scene.timeline->update(3);
    CHECK_EQ(scene.animated("l", "y1"), "1.010417in");
    CHECK_EQ(scene.animated("t", "stitchTiles"), "noStitch");
    CHECK_EQ(scene.animated("x", "x"), "3 4 5");
    // Nothing is written to the attributes themselves.
    CHECK_EQ(scene.by_id("l")->find_attribute("x1")->value, "10");
}

void test_transforms_and_motion()
{
    Scene scene("<g id=g transform='scale(2)'><animateTransform attributeName=transform type=rotate from='0 5 5' to='90 5 5' dur=4s additive=sum />"
                "<animateTransform attributeName=transform type=translate by='10 20' dur=4s additive=sum /></g>"
                "<g id=h transform='scale(2)'><animateTransform attributeName=transform type=scale from=1 to=3 dur=4s /></g>"
                "<g id=i><animate attributeName=transform from='scale(1)' to='scale(2)' dur=4s /></g>"
                "<rect id=m transform='scale(3)'><animateMotion path='M0,0 L100,0 L100,100' dur=4s rotate=auto /></rect>"
                "<line id=line x2=40 /><rect id=n><animateMotion dur=4s calcMode=linear><mpath href='#line'/></animateMotion></rect>"
                "<rect id=k><animateMotion path='M0,0 h100' keyPoints='1;0' keyTimes='0;1' dur=4s /></rect>");
    scene.timeline->start(0);
    scene.timeline->update(1);
    // Each transform after the ones under it; a replacing one alone.
    CHECK_EQ(scene.animated("g", "transform"), "scale(2) rotate(22.5 5 5) translate(2.5 5)");
    CHECK_EQ(scene.animated("h", "transform"), "scale(1.5 1.5)");
    // Only <animateTransform> animates a list of transforms.
    CHECK_EQ(scene.animated("i", "transform"), "-");
    // A motion goes in front of the target's own transform: half of the
    // first leg at an even pace, heading along it.
    CHECK_EQ(scene.animated("m", "transform"), "translate(50 0) scale(3)");
    CHECK_EQ(scene.animated("n", "transform"), "translate(10 0)");
    CHECK_EQ(scene.animated("k", "transform"), "translate(75 0)");
    scene.timeline->update(3);
    CHECK_EQ(scene.animated("m", "transform"), "translate(100 50) rotate(90) scale(3)");
}

void test_properties()
{
    // A presentation attribute is animated in the element's style: over
    // its base style, after its style attribute, under an !important rule.
    Scene scene("<style>#i { opacity: 0.25 !important }</style>"
                "<rect id=r fill=red opacity=0.5 width=10 style='fill-opacity: 0.2'>"
                "<animate attributeName=fill from='rgb(0,0,0)' to='rgb(100,200,0)' dur=4s />"
                "<animate attributeName=fill-opacity from=1 to=0 dur=4s />"
                "<animate attributeName=width by=20 dur=4s />"
                "<animate attributeName=visibility values='visible;hidden' dur=4s /></rect>"
                "<rect id=i><animate attributeName=opacity from=1 to=1 dur=4s /></rect>"
                "<rect id=c color=blue><animate attributeName=fill to=currentColor dur=4s fill=freeze /></rect>");
    scene.timeline->start(0);
    scene.timeline->update(1);
    css::StyleMap styles = css::resolve_styles(*scene.document);
    css::ComputedStyle const& r = styles.at(scene.by_id("r"));
    CHECK(r.fill.kind == css::SvgPaint::Kind::Color && r.fill.color.r == 25 && r.fill.color.g == 50 && r.fill.color.b == 0);
    CHECK_EQ(r.fill_opacity, 0.75f);
    CHECK(r.width.kind == css::LengthPercent::Kind::Px && r.width.value == 15.0f);
    CHECK(r.visibility == css::Visibility::Visible);
    CHECK_EQ(styles.at(scene.by_id("i")).opacity, 0.25f);
    // A geometry property is an attribute of the SVG DOM too.
    CHECK_EQ(scene.animated("r", "width"), "15");
    CHECK(!scene.timeline->animated_attribute(*scene.by_id("r"), "width")); // the renderer reads the style
    scene.timeline->update(3);
    styles = css::resolve_styles(*scene.document);
    CHECK(styles.at(scene.by_id("r")).visibility == css::Visibility::Hidden); // a keyword: one at a time
    scene.timeline->update(5);
    styles = css::resolve_styles(*scene.document);
    css::ComputedStyle const& c = styles.at(scene.by_id("c"));
    CHECK(c.fill.kind == css::SvgPaint::Kind::Color && c.fill.color.b == 255 && c.fill.color.r == 0);
    CHECK_EQ(styles.at(scene.by_id("r")).fill_opacity, 0.2f); // the animations are over
}

void test_tree_changes()
{
    // What an animation says is read again when it changes; one that
    // leaves the tree stops; a class it animates is what selectors match.
    Scene scene("<style>.on { opacity: 0.5 }</style><line id=l><animate id=a attributeName=x1 from=0 to=100 dur=4s />"
                "<set id=s attributeName=class to=on /></line><g systemLanguage='x-none'><line id=q><set attributeName=x1 to=5 /></line></g>");
    scene.timeline->start(0);
    scene.timeline->update(1);
    CHECK_EQ(scene.animated("l", "x1"), "25");
    CHECK_EQ(css::resolve_styles(*scene.document).at(scene.by_id("l")).opacity, 0.5f);
    CHECK(scene.by_id("l")->find_attribute("class") == nullptr);
    // Under an element that fails conditional processing nothing runs.
    CHECK_EQ(scene.animated("q", "x1"), "-");
    scene.set("a", "to", "200");
    scene.timeline->update(1);
    CHECK_EQ(scene.animated("l", "x1"), "50");
    scene.set("a", "attributeName", "y1");
    scene.timeline->update(1);
    CHECK_EQ(scene.animated("l", "x1"), "-");
    CHECK_EQ(scene.animated("l", "y1"), "50");
    // A begin that is written away takes its interval with it.
    scene.set("a", "begin", "10s");
    scene.timeline->update(1);
    CHECK_EQ(scene.animated("l", "y1"), "-");
    dom::Element* const set = scene.by_id("s");
    set->remove();
    scene.timeline->update(1);
    CHECK_EQ(css::resolve_styles(*scene.document).at(scene.by_id("l")).opacity, 1.0f);
}

}

int main()
{
    test_clock_values();
    test_segments();
    test_sandwich();
    test_intervals_and_events();
    test_clocks_and_seeking();
    test_attribute_values();
    test_transforms_and_motion();
    test_properties();
    test_tree_changes();
    return test::report("smil");
}
