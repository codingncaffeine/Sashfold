// Scrolling as the page has it (CSSOM View §4 to §6, css-scroll-snap-1,
// css-overflow-3's scroll-behavior): where a scroll a script asks for ends,
// at once or gliding, the snap points it and the reader's own scrolls come
// to rest on, and the scroll and scrollend events. The host moves the
// content; this decides where to.

#include "bindings/Internal.h"
#include "layout/ScrollSnap.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace sashfold::bindings {

namespace {

using Behavior = ScrollMoves::Behavior;

// How long after the reader's last push the scroll is over, and rests.
constexpr double reader_rest_ms = 150;

std::pair<double, double> place_of(Realm::Internals& in, dom::Element const* scroller)
{
    if (!scroller) {
        if (!in.hooks.scroll_position)
            return { 0, 0 };
        std::pair<int, int> const at = in.hooks.scroll_position(*in.document);
        return { at.first, at.second };
    }
    if (!in.hooks.element_scroll)
        return { 0, 0 };
    std::optional<ElementScroll> const at = in.hooks.element_scroll(*scroller);
    return at ? std::pair<double, double> { at->x, at->y } : std::pair<double, double> { 0, 0 };
}

// Moves a scroller through the host, which holds it within reach and says
// it scrolled; true when it moved.
bool move(Realm::Internals& in, dom::Element const* scroller, double x, double y)
{
    std::pair<double, double> const before = place_of(in, scroller);
    in.scrolling.by_script = true;
    if (!scroller) {
        if (in.hooks.scroll_to)
            in.hooks.scroll_to(*in.document, static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y)));
    } else if (in.hooks.scroll_element) {
        in.hooks.scroll_element(*scroller, static_cast<float>(x), static_cast<float>(y));
    }
    in.scrolling.by_script = false;
    return place_of(in, scroller) != before;
}

std::optional<layout::SnapContainer> container_of(Realm::Internals& in, dom::Element const* scroller)
{
    if (in.hooks.snap_container)
        return in.hooks.snap_container(*in.document, scroller);
    // A host that measures no snap points: the scroller from what it says
    // of its scroll, nothing to snap to.
    layout::SnapContainer made;
    if (!scroller) {
        std::pair<double, double> const at = place_of(in, nullptr);
        made.now = { static_cast<float>(at.first), static_cast<float>(at.second) };
        made.port[0] = in.hooks.viewport_width;
        made.port[1] = in.hooks.viewport_height;
        made.range[1] = std::numeric_limits<float>::max();
        return made;
    }
    if (!in.hooks.element_scroll)
        return std::nullopt;
    std::optional<ElementScroll> const at = in.hooks.element_scroll(*scroller);
    if (!at || !at->scrolls)
        return std::nullopt;
    made.now = { at->x, at->y };
    made.range[0] = at->range_x;
    made.range[1] = at->range_y;
    made.least[0] = at->least_x;
    made.least[1] = at->least_y;
    if (std::optional<LayoutBox> const box = client_box(in, *scroller)) {
        css::ComputedStyle const* const style = in.hooks.computed_style ? in.hooks.computed_style(*scroller) : nullptr;
        float const per = in.hooks.device_scale > 0 ? in.hooks.device_scale : 1.0f;
        float const across = style ? (style->border_left.width + style->border_right.width) / per : 0;
        float const down = style ? (style->border_top.width + style->border_bottom.width) / per : 0;
        made.port[0] = std::max(0.0f, box->width - across);
        made.port[1] = std::max(0.0f, box->height - down);
    }
    return made;
}

// scrollsnapchange or scrollsnapchanging (css-scroll-snap-2 §4), when what
// the scroller is, or will be, snapped to is not what the last one said.
void tell_snap(Realm::Internals& in, dom::Element const* scroller, bool changing)
{
    auto const found = in.scrolling.rests.find(scroller);
    if (found == in.scrolling.rests.end())
        return;
    ScrollMoves::Rest& rest = found->second;
    dom::Element const*(&told)[2] = changing ? rest.changing : rest.told;
    if (told[0] == rest.to[0] && told[1] == rest.to[1])
        return;
    std::copy(std::begin(rest.to), std::end(rest.to), told);
    if (scroller && (!scroller->is_connected() || &scroller->document() != in.document))
        return;
    dom::Element const* const block = rest.to[rest.block_across ? 0 : 1];
    dom::Element const* const along = rest.to[rest.block_across ? 1 : 0];
    in.post_task([&in, scroller, changing, block, along] {
        Realm::Internals::Entry const entry(in);
        js::Interpreter::Roots const roots(in.interpreter);
        EventObject* const event = in.new_event("SnapEvent", changing ? "scrollsnapchanging" : "scrollsnapchange", scroller == nullptr, false);
        in.interpreter.root(js::Value::object(event));
        event->is_trusted = true;
        auto const target = [&in](dom::Element const* element) {
            return element && element->is_connected() ? js::Value::object(in.wrap(const_cast<dom::Element&>(*element))) : js::Value::null();
        };
        event->detail_value = target(block);
        event->source_value = target(along);
        in.dispatch(*event, scroller ? in.wrap(const_cast<dom::Element&>(*scroller)) : in.wrap(*in.document));
    });
}

// What a scroller comes to rest on: the first time without a word.
void remember(Realm::Internals& in, dom::Element const* scroller, layout::SnapContainer const& container, layout::Snapped const& snapped)
{
    auto const [found, fresh] = in.scrolling.rests.try_emplace(scroller);
    ScrollMoves::Rest& rest = found->second;
    std::copy(std::begin(snapped.to), std::end(snapped.to), rest.to);
    rest.x = static_cast<double>(snapped.at.x);
    rest.y = static_cast<double>(snapped.at.y);
    rest.block_across = container.block_across;
    if (fresh) {
        std::copy(std::begin(rest.to), std::end(rest.to), rest.told);
        std::copy(std::begin(rest.to), std::end(rest.to), rest.changing);
    }
}

// A scroll's end is a whole 1/64 of a px, as layout's lengths are.
double settled(double value) { return std::round(value * 64) / 64; }

// The scroll of `scroller` is over: scrollend goes out after its scroll event.
void ended(Realm::Internals& in, dom::Element const* scroller)
{
    std::vector<dom::Element const*>& over = in.scrolling.over;
    if (std::find(over.begin(), over.end(), scroller) == over.end())
        over.push_back(scroller);
    tell_snap(in, scroller, true);
    tell_snap(in, scroller, false);
    queue_scroll_events(in);
}

void stop_ride(Realm::Internals& in, dom::Element const* scroller)
{
    std::erase_if(in.scrolling.rides, [&](ScrollMoves::Ride const& ride) { return ride.scroller == scroller; });
}

void ride_to(Realm::Internals& in, dom::Element const* scroller, std::pair<double, double> from, double x, double y)
{
    stop_ride(in, scroller);
    double const distance = std::max(std::fabs(x - from.first), std::fabs(y - from.second));
    // As Chrome glides one: by the root of the distance, 0.72 s at most.
    double const lasts = std::min(std::sqrt(distance), 43.2) / 60 * 1000;
    in.scrolling.rides.push_back({ scroller, from.first, from.second, x, y, from.first, from.second, in.now(), lasts });
    wish_for_scroll_frames(in);
}

}

void queue_scroll_events(Realm::Internals& in)
{
    if (in.scroll_task_queued)
        return;
    in.scroll_task_queued = true;
    in.post_task([&in] {
        in.scroll_task_queued = false;
        std::vector<dom::Element const*> const elements = std::move(in.scrolled_elements);
        in.scrolled_elements.clear();
        std::vector<dom::Element const*> const over = std::move(in.scrolling.over);
        in.scrolling.over.clear();
        bool const page = in.page_scrolled;
        in.page_scrolled = false;
        auto const tell = [&in](dom::Element const* scroller, char const* type) {
            if (!scroller)
                in.realm.dispatch_event(in.document, type, EventInit { true, false, false });
            else if (scroller->is_connected() && &scroller->document() == in.document)
                in.realm.dispatch_event(const_cast<dom::Element*>(scroller), type);
        };
        if (page)
            tell(nullptr, "scroll");
        for (dom::Element const* const moved : elements)
            tell(moved, "scroll");
        for (dom::Element const* const scroller : over)
            tell(scroller, "scrollend");
    });
}

bool scrolls_want_frame(Realm::Internals const& in)
{
    return !in.scrolling.rides.empty() || !in.scrolling.pushed.empty();
}

void scroll_to_place(Realm::Internals& in, dom::Element const* scroller, std::optional<double> x, std::optional<double> y,
    ScrollMoves::Behavior behavior, layout::SnapIntent intent)
{
    std::pair<double, double> const from = place_of(in, scroller);
    double to_x = x && std::isfinite(*x) ? *x : x ? 0 : from.first;
    double to_y = y && std::isfinite(*y) ? *y : y ? 0 : from.second;
    std::optional<layout::SnapContainer> const container = container_of(in, scroller);
    bool smooth = behavior == Behavior::Smooth;
    if (container) {
        smooth = smooth || (behavior == Behavior::Auto && container->smooth);
        to_x = std::clamp(to_x, static_cast<double>(container->least[0]), static_cast<double>(std::max(container->least[0], container->range[0])));
        to_y = std::clamp(to_y, static_cast<double>(container->least[1]), static_cast<double>(std::max(container->least[1], container->range[1])));
        if (container->snaps[0] || container->snaps[1]) {
            layout::Snapped const rest = layout::snap(*container, { static_cast<float>(from.first), static_cast<float>(from.second) },
                { static_cast<float>(to_x), static_cast<float>(to_y) }, intent);
            remember(in, scroller, *container, rest);
            tell_snap(in, scroller, true);
            if (rest.to[0])
                to_x = static_cast<double>(rest.at.x);
            if (rest.to[1])
                to_y = static_cast<double>(rest.at.y);
        }
    }
    std::erase_if(in.scrolling.pushed, [&](ScrollMoves::Push const& push) { return push.scroller == scroller; });
    if (smooth && container) {
        if (to_x != from.first || to_y != from.second)
            ride_to(in, scroller, from, to_x, to_y);
        else
            stop_ride(in, scroller);
        return;
    }
    stop_ride(in, scroller);
    if (move(in, scroller, to_x, to_y))
        ended(in, scroller);
}

void advance_scrolls(Realm::Internals& in, double now)
{
    std::vector<ScrollMoves::Ride> const rides = std::move(in.scrolling.rides);
    in.scrolling.rides.clear();
    for (ScrollMoves::Ride ride : rides) {
        // The reader or another scroll moved it since: it is theirs.
        std::pair<double, double> const at = place_of(in, ride.scroller);
        if (std::fabs(at.first - ride.last_x) > 1 || std::fabs(at.second - ride.last_y) > 1)
            continue;
        double const t = ride.lasts > 0 ? std::clamp((now - ride.started) / ride.lasts, 0.0, 1.0) : 1.0;
        double const eased = t * t * (3 - 2 * t);
        move(in, ride.scroller, ride.from_x + (ride.to_x - ride.from_x) * eased, ride.from_y + (ride.to_y - ride.from_y) * eased);
        if (t >= 1) {
            ended(in, ride.scroller);
            continue;
        }
        std::pair<double, double> const stands = place_of(in, ride.scroller);
        ride.last_x = stands.first;
        ride.last_y = stands.second;
        in.scrolling.rides.push_back(ride);
    }
    std::vector<ScrollMoves::Push> const pushed = std::move(in.scrolling.pushed);
    in.scrolling.pushed.clear();
    for (ScrollMoves::Push const& push : pushed) {
        if (now - push.last < reader_rest_ms) {
            in.scrolling.pushed.push_back(push);
            continue;
        }
        std::pair<double, double> const at = place_of(in, push.scroller);
        std::optional<layout::SnapContainer> const container = container_of(in, push.scroller);
        if (container && (container->snaps[0] || container->snaps[1])) {
            auto const rested = in.scrolling.rests.find(push.scroller);
            layout::ScrollOffset const stands { static_cast<float>(at.first), static_cast<float>(at.second) };
            layout::ScrollOffset const from = rested == in.scrolling.rests.end()
                ? stands
                : layout::ScrollOffset { static_cast<float>(rested->second.x), static_cast<float>(rested->second.y) };
            layout::Snapped const rest = layout::snap(*container, from, stands, layout::SnapIntent::Way);
            remember(in, push.scroller, *container, rest);
            tell_snap(in, push.scroller, true);
            if (std::fabs(rest.at.x - stands.x) >= 0.5f || std::fabs(rest.at.y - stands.y) >= 0.5f) {
                ride_to(in, push.scroller, at, static_cast<double>(rest.at.x), static_cast<double>(rest.at.y));
                continue;
            }
        }
        ended(in, push.scroller);
    }
}

bool snap_after_layout(Realm::Internals& in)
{
    // Only a document some box of which ever asked to snap is looked over.
    if (!css::snapping_ever_asked() || !in.hooks.snapping_scrollers || in.scrolling.looked_at == in.mutations + 1)
        return false;
    in.scrolling.looked_at = in.mutations + 1;
    bool any = false;
    for (dom::Element const* const scroller : in.hooks.snapping_scrollers(*in.document)) {
        // One on its way, or in the reader's hands, rests when it gets there.
        if (std::any_of(in.scrolling.rides.begin(), in.scrolling.rides.end(), [&](ScrollMoves::Ride const& ride) { return ride.scroller == scroller; })
            || std::any_of(in.scrolling.pushed.begin(), in.scrolling.pushed.end(), [&](ScrollMoves::Push const& push) { return push.scroller == scroller; }))
            continue;
        std::optional<layout::SnapContainer> const container = container_of(in, scroller);
        if (!container || container->areas.empty())
            continue;
        std::optional<layout::Snapped> rest;
        if (auto const rested = in.scrolling.rests.find(scroller); rested != in.scrolling.rests.end())
            rest = layout::snap_again(*container, rested->second.to);
        if (!rest)
            rest = layout::snap(*container, container->now, container->now, layout::SnapIntent::Place);
        remember(in, scroller, *container, *rest);
        if (std::fabs(rest->at.x - container->now.x) >= 0.5f || std::fabs(rest->at.y - container->now.y) >= 0.5f) {
            if (move(in, scroller, static_cast<double>(rest->at.x), static_cast<double>(rest->at.y))) {
                ended(in, scroller);
                any = true;
            }
        } else {
            tell_snap(in, scroller, true);
            tell_snap(in, scroller, false);
        }
    }
    return any;
}

std::optional<ScrollMoves::Behavior> scroll_behavior_argument(Realm::Internals& in, js::Value const& options)
{
    if (!options.is_object())
        return Behavior::Auto;
    std::optional<js::Value> const value = in.interpreter.get(options, "behavior");
    if (!value)
        return std::nullopt;
    if (value->is_undefined())
        return Behavior::Auto;
    std::optional<std::string> const word = in.to_utf8(*value);
    if (!word)
        return std::nullopt;
    if (*word == "auto")
        return Behavior::Auto;
    if (*word == "instant")
        return Behavior::Instant;
    if (*word == "smooth")
        return Behavior::Smooth;
    in.interpreter.throw_type_error("The provided value '" + *word + "' is not a valid enum value of type ScrollBehavior.");
    return std::nullopt;
}

namespace {

// How far a port must move on one axis for a box to stand where `how` says,
// the box taken with its scroll-margin and the port less its scroll-padding.
double distance_to(float box_start, float box_end, float port_start, float port_end, std::string_view how)
{
    float const box_size = box_end - box_start;
    float const port_size = port_end - port_start;
    float moved = box_start - port_start;
    if (how == "center-if-needed" && box_start >= port_start && box_end <= port_end) {
        moved = 0; // (scrollIntoViewIfNeeded: in sight as it is)
    } else if (how == "center" || how == "center-if-needed") {
        moved = (box_start + box_end) / 2 - (port_start + port_end) / 2;
    } else if (how == "end") {
        moved = box_end - port_end;
    } else if (how == "nearest") {
        // The nearer edge, or neither when it is in sight or covers it all.
        if ((box_start >= port_start && box_end <= port_end) || (box_start < port_start && box_end > port_end))
            moved = 0;
        else if ((box_start < port_start && box_size > port_size) || (box_end > port_end && box_size <= port_size))
            moved = box_end - port_end;
    }
    return static_cast<double>(moved);
}

}

void scroll_into_view(Realm::Internals& in, dom::Element& element, std::string const& block, std::string const& inline_side,
    ScrollMoves::Behavior behavior, bool nearest_container)
{
    auto const style_of = [&in](dom::Element const& e) { return in.hooks.computed_style ? in.hooks.computed_style(e) : nullptr; };
    std::array<float, 4> margin {};
    if (css::ComputedStyle const* const style = style_of(element))
        margin = css::scroll_style_of(*style).margin;
    if (in.hooks.device_scale > 0) {
        for (float& side : margin)
            side /= static_cast<float>(in.hooks.device_scale);
    }
    // What the scrollers inside move the element by on their way, which a
    // glide has not done yet.
    double gone_x = 0;
    double gone_y = 0;
    std::pair<bool, bool> moves { true, true }; // the axes the scroller moves it along
    auto const show = [&](dom::Element const* scroller, layout::SnapContainer const& container, float port_x, float port_y) {
        std::optional<LayoutBox> const target = client_box(in, element);
        if (!target)
            return;
        dom::Element const* const reads = scroller ? scroller : &element;
        css::ComputedStyle const* const style = style_of(*reads);
        bool const vertical = style && css::is_vertical(style->writing_mode);
        auto const turned = [](std::string const& how) { return how == "start" ? std::string("end") : how == "end" ? std::string("start") : how; };
        std::string across = vertical ? block : inline_side;
        std::string const down = vertical ? inline_side : block;
        if (style && (vertical ? css::blocks_run_left(style->writing_mode) : style->direction == css::Direction::Rtl))
            across = turned(across);
        float const left = target->x - margin[3] - static_cast<float>(gone_x);
        float const top = target->y - margin[0] - static_cast<float>(gone_y);
        double const dx = distance_to(left, left + target->width + margin[1] + margin[3], port_x + container.inset_start[0],
            port_x + container.port[0] - container.inset_end[0], across);
        double const dy = distance_to(top, top + target->height + margin[0] + margin[2], port_y + container.inset_start[1],
            port_y + container.port[1] - container.inset_end[1], down);
        // Where it is when it need not move; else a whole 1/64 px, within reach.
        auto const to = [&](double now, double by, float least, float range) {
            return std::fabs(by) < 1e-3 ? now : std::clamp(settled(now + by), static_cast<double>(least), std::max(static_cast<double>(least), static_cast<double>(range)));
        };
        scroll_to_place(in, scroller, to(static_cast<double>(container.now.x), moves.first ? dx : 0.0, container.least[0], container.range[0]),
            to(static_cast<double>(container.now.y), moves.second ? dy : 0.0, container.least[1], container.range[1]), behavior,
            layout::SnapIntent::Place);
        for (ScrollMoves::Ride const& ride : in.scrolling.rides) {
            if (ride.scroller == scroller) {
                gone_x += ride.to_x - ride.from_x;
                gone_y += ride.to_y - ride.from_y;
            }
        }
    };
    bool fixed = false;
    bool stuck = false;
    for (dom::Node* node = &element; node != nullptr && node->is_element(); node = dom::flat_parent(*node)) {
        auto& ancestor = static_cast<dom::Element&>(*node);
        if (css::ComputedStyle const* const style = style_of(ancestor); style && style->position == css::Position::Fixed)
            fixed = true;
        if (css::ComputedStyle const* const style = style_of(ancestor); style && style->position == css::Position::Sticky)
            stuck = true;
        if (&ancestor == &element)
            continue;
        if (ancestor.parent() && ancestor.parent()->type() == dom::NodeType::Document)
            break;
        std::optional<layout::SnapContainer> container = container_of(in, &ancestor);
        if (!container)
            continue;
        // A box stuck to the scroller is where it is shown: its padding does
        // not move it on.
        if (stuck) {
            container->inset_start[0] = container->inset_start[1] = 0;
            container->inset_end[0] = container->inset_end[1] = 0;
        }
        std::optional<LayoutBox> const port = client_box(in, ancestor);
        css::ComputedStyle const* const style = style_of(ancestor);
        if (!port || !style)
            continue;
        float const per = in.hooks.device_scale > 0 ? static_cast<float>(in.hooks.device_scale) : 1.0f;
        show(&ancestor, *container, port->x + style->border_left.width / per, port->y + style->border_top.width / per);
        stuck = false;
        if (nearest_container)
            return;
    }
    // A box fixed to the viewport, and what is inside one, stays where it
    // is however the page is scrolled: the page is not moved for it, unless
    // it follows an anchor that goes with the page.
    if (fixed)
        moves = in.hooks.follows_page ? in.hooks.follows_page(element) : std::pair { false, false };
    if ((!moves.first && !moves.second) || !in.hooks.scroll_to)
        return;
    if (in.hooks.refresh_viewport)
        in.hooks.refresh_viewport();
    std::optional<layout::SnapContainer> page = container_of(in, nullptr);
    if (!page) {
        page.emplace();
        page->port[0] = in.hooks.viewport_width;
        page->port[1] = in.hooks.viewport_height;
        std::pair<double, double> const at = place_of(in, nullptr);
        page->now = { static_cast<float>(at.first), static_cast<float>(at.second) };
        page->range[1] = std::numeric_limits<float>::max();
    }
    show(nullptr, *page, 0, 0);
}

// What focus() scrolls (HTML §6.6.6, "scroll into view" with block and
// inline "nearest").
void scroll_into_view_nearest(Realm::Internals& in, dom::Element& element)
{
    scroll_into_view(in, element, "nearest", "nearest", Behavior::Auto, false);
}

void Realm::show_element(dom::Element& element)
{
    if (!m_internals->ended)
        scroll_into_view(*m_internals, element, "start", "nearest", Behavior::Auto, false);
}

void Realm::scrolled(dom::Element const* element)
{
    Internals& in = *m_internals;
    if (in.ended)
        return;
    if (element == nullptr)
        in.page_scrolled = true;
    else if (std::find(in.scrolled_elements.begin(), in.scrolled_elements.end(), element) == in.scrolled_elements.end())
        in.scrolled_elements.push_back(element);
    // The reader's own: over, and at rest, once no push has come for a while.
    if (!in.scrolling.by_script) {
        stop_ride(in, element);
        auto const push = std::find_if(in.scrolling.pushed.begin(), in.scrolling.pushed.end(),
            [&](ScrollMoves::Push const& one) { return one.scroller == element; });
        if (push != in.scrolling.pushed.end())
            push->last = in.now();
        else
            in.scrolling.pushed.push_back({ element, in.now() });
        wish_for_scroll_frames(in);
    }
    queue_scroll_events(in);
}

}
