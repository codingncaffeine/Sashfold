#include "css/ShapeOutside.h"

#include "css/Interpolation.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace sashfold::css {

std::string object_view_box_text(ObjectViewBox const& box, std::function<std::string(LengthPercent const&)> const& length_text)
{
    std::string side[4];
    for (std::size_t i = 0; i < 4; ++i)
        side[i] = box.automatic[i] ? std::string("auto") : length_text(box.values[i]);
    if (box.kind != ObjectViewBox::Kind::Inset)
        return std::string(box.kind == ObjectViewBox::Kind::Rect ? "rect(" : "xywh(") + side[0] + " " + side[1] + " " + side[2] + " " + side[3] + ")";
    std::string out = "inset(" + side[0];
    if (side[3] != side[1])
        out += " " + side[1] + " " + side[2] + " " + side[3];
    else if (side[2] != side[0])
        out += " " + side[1] + " " + side[2];
    else if (side[1] != side[0])
        out += " " + side[1];
    return out + ")";
}

std::string clip_path_text(ClipPath const& clip, ClipPath::Box usual, std::function<std::string(LengthPercent const&)> const& length_text)
{
    using Shape = ClipPath::Shape;
    auto const radius = [&](ClipPath::Radius const& r) {
        return r.kind == ClipPath::Radius::Kind::ClosestSide ? std::string("closest-side")
            : r.kind == ClipPath::Radius::Kind::FarthestSide ? std::string("farthest-side") : length_text(r.length);
    };
    // A radius left at its usual side, and a center nobody wrote, go unsaid.
    auto const round_shape = [&](std::string const& radii) {
        if (!clip.center_given)
            return radii;
        return (radii.empty() ? "" : radii + " ") + "at " + length_text(clip.center_x) + " " + length_text(clip.center_y);
    };
    std::string out;
    switch (clip.shape) {
    case Shape::Box: break;
    case Shape::Inset: {
        // The offsets in their shortest form, as the sides of a margin are.
        std::string const side[4] = { length_text(clip.inset[0]), length_text(clip.inset[1]), length_text(clip.inset[2]), length_text(clip.inset[3]) };
        out = "inset(" + side[0];
        if (side[3] != side[1])
            out += " " + side[1] + " " + side[2] + " " + side[3];
        else if (side[2] != side[0])
            out += " " + side[1] + " " + side[2];
        else if (side[1] != side[0])
            out += " " + side[1];
        bool round = false;
        bool elliptical = false;
        for (std::size_t i = 0; i < 8; ++i)
            round = round || clip.radii[i].value != 0 || clip.radii[i].percent != 0;
        for (std::size_t i = 0; i < 4; ++i)
            elliptical = elliptical || length_text(clip.radii[i * 2]) != length_text(clip.radii[i * 2 + 1]);
        if (round) {
            auto const four = [&](std::size_t from) {
                std::string const c[4] = { length_text(clip.radii[from]), length_text(clip.radii[from + 2]), length_text(clip.radii[from + 4]), length_text(clip.radii[from + 6]) };
                std::string text = c[0];
                if (c[3] != c[1])
                    text += " " + c[1] + " " + c[2] + " " + c[3];
                else if (c[2] != c[0])
                    text += " " + c[1] + " " + c[2];
                else if (c[1] != c[0])
                    text += " " + c[1];
                return text;
            };
            out += " round " + four(0);
            if (elliptical)
                out += " / " + four(1);
        }
        out += ")";
        break;
    }
    case Shape::Circle:
        out = "circle(" + round_shape(clip.radius_x.kind == ClipPath::Radius::Kind::ClosestSide ? "" : radius(clip.radius_x)) + ")";
        break;
    case Shape::Ellipse:
        out = "ellipse("
            + round_shape(clip.radius_x.kind == ClipPath::Radius::Kind::ClosestSide && clip.radius_y.kind == ClipPath::Radius::Kind::ClosestSide
                      ? ""
                      : radius(clip.radius_x) + " " + radius(clip.radius_y))
            + ")";
        break;
    case Shape::Polygon:
        out = clip.even_odd ? "polygon(evenodd, " : "polygon(";
        for (std::size_t i = 0; i < clip.points.size(); ++i)
            out += (i == 0 ? "" : ", ") + length_text(clip.points[i].first) + " " + length_text(clip.points[i].second);
        out += ")";
        break;
    case Shape::Path:
        out = std::string(clip.even_odd ? "path(evenodd, \"" : "path(\"") + clip.path + "\")";
        break;
    case Shape::Commands: {
        using Command = ClipPath::Command;
        out = std::string(clip.even_odd ? "shape(evenodd from " : "shape(from ") + length_text(clip.from_x) + " " + length_text(clip.from_y);
        for (Command const& command : clip.commands) {
            out += ", ";
            if (command.verb == Command::Verb::Close) {
                out += "close";
                continue;
            }
            static constexpr char const* verbs[] = { "move", "line", "hline", "vline", "curve", "smooth", "arc", "close" };
            out += std::string(verbs[static_cast<std::size_t>(command.verb)]) + (command.by ? " by " : " to ");
            if (command.verb == Command::Verb::HLine)
                out += length_text(command.x);
            else if (command.verb == Command::Verb::VLine)
                out += length_text(command.y);
            else
                out += length_text(command.x) + " " + length_text(command.y);
            for (std::size_t i = 0; i < command.controls; ++i) {
                out += std::string(i == 0 ? " with " : " / ") + length_text(command.control_x[i]) + " " + length_text(command.control_y[i]);
                // What a `by` or a `to` measures from anyway goes unsaid.
                Command::From const from = command.control_from[i];
                if (from == Command::From::End)
                    out += " from end";
                else if (from == Command::From::Start && !command.by)
                    out += " from start";
                else if (from == Command::From::Origin && command.by)
                    out += " from origin";
            }
            if (command.verb == Command::Verb::Arc) {
                out += " of " + length_text(command.radius_x);
                if (command.two_radii)
                    out += " " + length_text(command.radius_y);
                if (command.clockwise)
                    out += " cw";
                if (command.large)
                    out += " large";
                if (command.rotate != 0) {
                    char text[32];
                    std::snprintf(text, sizeof text, "%g", static_cast<double>(command.rotate));
                    out += std::string(" rotate ") + text + "deg";
                }
            }
        }
        out += ")";
        break;
    }
    }
    static constexpr char const* boxes[] = { "border-box", "padding-box", "content-box", "margin-box" };
    if (clip.shape == Shape::Box || clip.box != usual)
        out += (out.empty() ? "" : " ") + std::string(boxes[static_cast<std::size_t>(clip.box)]);
    return out;
}

namespace {

std::optional<LengthPercent> mixed(LengthPercent const& a, LengthPercent const& b, double p)
{
    auto const parts = [](LengthPercent const& l) -> std::optional<std::pair<double, double>> {
        switch (l.kind) {
        case LengthPercent::Kind::Px: return std::pair { static_cast<double>(l.value), 0.0 };
        case LengthPercent::Kind::Percent: return std::pair { 0.0, static_cast<double>(l.value) };
        case LengthPercent::Kind::Calc: return std::pair { static_cast<double>(l.value), static_cast<double>(l.percent) };
        default: return std::nullopt;
        }
    };
    auto const from = parts(a);
    auto const to = parts(b);
    if (!from || !to)
        return a == b ? std::optional(a) : std::nullopt;
    double const px = from->first + (to->first - from->first) * p;
    double const percent = from->second + (to->second - from->second) * p;
    // Two percentages stay one, at zero too.
    if (a.kind == LengthPercent::Kind::Percent && b.kind == LengthPercent::Kind::Percent)
        return LengthPercent::percent_of(static_cast<float>(percent));
    return LengthPercent::calc(static_cast<float>(px), static_cast<float>(percent));
}

bool mix_radius(ClipPath::Radius const& a, ClipPath::Radius const& b, double p, ClipPath::Radius& out)
{
    if (a.kind != b.kind)
        return false;
    out.kind = a.kind;
    if (a.kind != ClipPath::Radius::Kind::Length)
        return true;
    std::optional<LengthPercent> length = mixed(a.length, b.length, p);
    if (!length)
        return false;
    if (length->kind != LengthPercent::Kind::Calc)
        length->value = std::max(0.0f, length->value);
    out.length = *length;
    return true;
}

// Path data as its commands and its numbers in order.
struct PathParts {
    std::string commands;
    std::vector<double> numbers;
};

PathParts parts_of(std::string const& data)
{
    PathParts parts;
    char const* at = data.c_str();
    char const* const end = at + data.size();
    while (at < end) {
        if (std::isalpha(static_cast<unsigned char>(*at))) {
            parts.commands += *at++;
            continue;
        }
        char* after = nullptr;
        double const number = std::strtod(at, &after);
        if (after == at) {
            ++at;
            continue;
        }
        parts.commands += '#';
        parts.numbers.push_back(number);
        at = after;
    }
    return parts;
}

}

std::shared_ptr<ClipPath const> interpolate_shapes(ClipPath const& a, ClipPath const& b, double p)
{
    if (a.shape != b.shape || a.box != b.box || a.even_odd != b.even_odd)
        return nullptr;
    ClipPath out = a;
    out.center_given = a.center_given || b.center_given;
    auto const mix_into = [p](LengthPercent const& from, LengthPercent const& to, LengthPercent& into) {
        std::optional<LengthPercent> const made = mixed(from, to, p);
        if (made)
            into = *made;
        return made.has_value();
    };
    switch (a.shape) {
    case ClipPath::Shape::Box:
        return nullptr;
    case ClipPath::Shape::Inset:
        for (std::size_t i = 0; i < 4; ++i) {
            if (!mix_into(a.inset[i], b.inset[i], out.inset[i]))
                return nullptr;
        }
        for (std::size_t i = 0; i < 8; ++i) {
            if (!mix_into(a.radii[i], b.radii[i], out.radii[i]))
                return nullptr;
            if (out.radii[i].kind != LengthPercent::Kind::Calc)
                out.radii[i].value = std::max(0.0f, out.radii[i].value);
        }
        break;
    case ClipPath::Shape::Circle:
    case ClipPath::Shape::Ellipse:
        if (!mix_radius(a.radius_x, b.radius_x, p, out.radius_x) || !mix_radius(a.radius_y, b.radius_y, p, out.radius_y)
            || !mix_into(a.center_x, b.center_x, out.center_x) || !mix_into(a.center_y, b.center_y, out.center_y))
            return nullptr;
        break;
    case ClipPath::Shape::Polygon:
        if (a.points.size() != b.points.size())
            return nullptr;
        for (std::size_t i = 0; i < a.points.size(); ++i) {
            if (!mix_into(a.points[i].first, b.points[i].first, out.points[i].first)
                || !mix_into(a.points[i].second, b.points[i].second, out.points[i].second))
                return nullptr;
        }
        break;
    case ClipPath::Shape::Path: {
        PathParts const from = parts_of(a.path);
        PathParts const to = parts_of(b.path);
        if (from.commands != to.commands)
            return nullptr;
        out.path.clear();
        std::size_t at = 0;
        for (char const command : from.commands) {
            if (!out.path.empty())
                out.path += ' ';
            if (command != '#') {
                out.path += command;
                continue;
            }
            char text[32];
            std::snprintf(text, sizeof text, "%.6g", from.numbers[at] + (to.numbers[at] - from.numbers[at]) * p);
            out.path += text;
            ++at;
        }
        break;
    }
    case ClipPath::Shape::Commands: {
        // The same commands said the same way: each coordinate mixes.
        if (a.commands.size() != b.commands.size() || !mix_into(a.from_x, b.from_x, out.from_x) || !mix_into(a.from_y, b.from_y, out.from_y))
            return nullptr;
        for (std::size_t i = 0; i < a.commands.size(); ++i) {
            ClipPath::Command const& from = a.commands[i];
            ClipPath::Command const& to = b.commands[i];
            ClipPath::Command& mixed = out.commands[i];
            if (from.verb != to.verb || from.by != to.by || from.controls != to.controls || from.control_from[0] != to.control_from[0]
                || from.control_from[1] != to.control_from[1] || from.clockwise != to.clockwise || from.large != to.large
                || from.two_radii != to.two_radii)
                return nullptr;
            if (!mix_into(from.x, to.x, mixed.x) || !mix_into(from.y, to.y, mixed.y) || !mix_into(from.radius_x, to.radius_x, mixed.radius_x)
                || !mix_into(from.radius_y, to.radius_y, mixed.radius_y))
                return nullptr;
            for (std::size_t c = 0; c < from.controls; ++c) {
                if (!mix_into(from.control_x[c], to.control_x[c], mixed.control_x[c]) || !mix_into(from.control_y[c], to.control_y[c], mixed.control_y[c]))
                    return nullptr;
            }
            mixed.rotate = static_cast<float>(static_cast<double>(from.rotate) + (static_cast<double>(to.rotate) - static_cast<double>(from.rotate)) * p);
        }
        break;
    }
    }
    return std::make_shared<ClipPath const>(std::move(out));
}

void edit_shape_outside(ComputedStyle& style, std::function<void(ShapeOutside&)> const& change)
{
    ShapeOutside next = style.shape_outside ? *style.shape_outside : ShapeOutside {};
    change(next);
    if (!next.wraps() && next.margin == LengthPercent::px(0) && next.threshold == 0)
        style.shape_outside = nullptr;
    else
        style.shape_outside = std::make_shared<ShapeOutside const>(std::move(next));
}

}
