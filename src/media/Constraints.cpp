#include "media/Constraints.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace sashfold::media {

namespace {

// Two numbers a page and a camera write differently and mean alike: 29.97
// and 30000/1001, 1.7777 and 16/9.
constexpr double near_enough = 0.0005;

// What a video runs at when nobody says (§11.3.1's own recommendation).
constexpr double default_width = 640;
constexpr double default_height = 480;
constexpr double default_rate = 30;

bool ranged(Property p)
{
    PropertyType const type = info_of(p).type;
    return type == PropertyType::Integer || type == PropertyType::Number;
}

double slack(Property p, double value)
{
    return info_of(p).type == PropertyType::Integer ? 0 : std::abs(value) * near_enough;
}

// Leaves in the domain what the constraint allows; false when that is
// nothing. A bare value is a requirement only in an advanced set.
bool narrow(Domain& domain, Constraint const& constraint, bool bare_is_exact)
{
    if (ranged(constraint.property)) {
        std::optional<double> const& exact = !constraint.exact && constraint.bare && bare_is_exact ? constraint.ideal : constraint.exact;
        double low = domain.min;
        double high = domain.max;
        auto const at_least = [&](double value) {
            if (value > high && value <= high + slack(constraint.property, value))
                value = high;
            low = std::max(low, value);
        };
        auto const at_most = [&](double value) {
            if (value < low && value >= low - slack(constraint.property, value))
                value = low;
            high = std::min(high, value);
        };
        if (constraint.min)
            at_least(*constraint.min);
        if (constraint.max)
            at_most(*constraint.max);
        if (exact) {
            at_least(*exact);
            at_most(*exact);
        }
        // (A minimum over the maximum leaves nothing, whatever the device.)
        if (low > high || (constraint.min && constraint.max && *constraint.min > *constraint.max))
            return false;
        domain.min = low;
        domain.max = high;
        return true;
    }
    std::vector<Choice> const& exact = !constraint.exact_of.empty() || !constraint.bare || !bare_is_exact ? constraint.exact_of : constraint.ideal_of;
    if (exact.empty())
        return true;
    std::vector<Choice> kept;
    for (Choice const& choice : domain.any) {
        if (std::find(exact.begin(), exact.end(), choice) != exact.end())
            kept.push_back(choice);
    }
    if (kept.empty())
        return false;
    domain.any = std::move(kept);
    return true;
}

// Whether the constraint requires anything at all.
bool requires_something(Constraint const& c, bool bare_is_exact)
{
    if (c.min || c.max || c.exact || !c.exact_of.empty())
        return true;
    return c.bare && bare_is_exact && (c.ideal || !c.ideal_of.empty());
}

// The width, the height and their ratio hold each other: what is left of
// each after the other two were narrowed. False when no size is left.
bool settle_shape(Candidate& candidate)
{
    std::optional<Domain>& width = candidate[Property::Width];
    std::optional<Domain>& height = candidate[Property::Height];
    std::optional<Domain>& ratio = candidate[Property::AspectRatio];
    if (!width || !height || !ratio)
        return true;
    double const low = width->min / std::max(1.0, height->max);
    double const high = width->max / std::max(1.0, height->min);
    // (A ratio of whole pixels is only ever nearly the one asked for.)
    double const give = std::max(1 / std::max(1.0, height->max), near_enough) * std::max(1.0, ratio->min);
    if (ratio->min > high + give || ratio->max < low - give)
        return false;
    ratio->min = std::clamp(ratio->min, low, high);
    ratio->max = std::clamp(ratio->max, low, high);
    return true;
}

// The first constraint of the set the candidate cannot meet; nothing when
// it meets them all, and is narrowed to what does.
std::optional<Property> apply_set(Candidate& candidate, ConstraintSet const& set, bool bare_is_exact, bool video)
{
    for (Constraint const& constraint : set) {
        PropertyInfo const& info = info_of(constraint.property);
        if (video ? !info.video : !info.audio)
            continue; // not a property of this kind of track: nothing is asked
        std::optional<Domain>& domain = candidate[constraint.property];
        if (!domain) {
            if (requires_something(constraint, bare_is_exact))
                return constraint.property;
            continue;
        }
        if (!narrow(*domain, constraint, bare_is_exact))
            return constraint.property;
    }
    if (video && !settle_shape(candidate)) {
        for (Constraint const& constraint : set) {
            if (constraint.property == Property::AspectRatio)
                return Property::AspectRatio;
        }
        return set.empty() ? Property::Width : set.front().property;
    }
    return std::nullopt;
}

Constraint const* find(ConstraintSet const& set, Property p)
{
    auto const it = std::find_if(set.begin(), set.end(), [p](Constraint const& c) { return c.property == p; });
    return it == set.end() ? nullptr : &*it;
}

std::optional<double> ideal_number(ConstraintSet const& set, Property p)
{
    Constraint const* const c = find(set, p);
    return c ? c->ideal : std::nullopt;
}

double within(Domain const& domain, double value) { return std::clamp(value, domain.min, domain.max); }

double apart(double actual, double ideal)
{
    if (actual == ideal)
        return 0;
    return std::abs(actual - ideal) / std::max(std::abs(actual), std::abs(ideal));
}

// The width and height of a video, nearest to what was asked for: a size
// given one side only keeps the camera's own shape.
void choose_size(Candidate const& candidate, ConstraintSet const& basic, Settings& settings)
{
    Domain const& width = *candidate[Property::Width];
    Domain const& height = *candidate[Property::Height];
    Domain const ratio = candidate[Property::AspectRatio].value_or(Domain { 0, std::numeric_limits<double>::max(), {} });
    std::optional<double> const w = ideal_number(basic, Property::Width);
    std::optional<double> const h = ideal_number(basic, Property::Height);
    std::optional<double> const r = ideal_number(basic, Property::AspectRatio);
    double const native = candidate.native_width / std::max(1.0, candidate.native_height);
    double const shape = std::max(near_enough, within(ratio, r ? *r : w && h && *h > 0 ? *w / *h : native));
    double chosen_width = 0;
    double chosen_height = 0;
    if (w || !h) {
        chosen_width = within(width, w.value_or(candidate.native_width));
        chosen_height = within(height, std::round(chosen_width / shape));
        // The height would not follow: the width follows it.
        if (double const got = chosen_width / std::max(1.0, chosen_height); got < ratio.min || got > ratio.max || (!w && got != shape))
            chosen_width = within(width, std::round(chosen_height * shape));
    } else {
        chosen_height = within(height, *h);
        chosen_width = within(width, std::round(chosen_height * shape));
        if (double const got = chosen_width / std::max(1.0, chosen_height); got < ratio.min || got > ratio.max)
            chosen_height = within(height, std::round(chosen_width / shape));
    }
    settings[Property::Width] = std::round(chosen_width);
    settings[Property::Height] = std::round(chosen_height);
    settings[Property::AspectRatio] = std::round(chosen_width) / std::max(1.0, std::round(chosen_height));
}

Settings choose(Candidate const& candidate, ConstraintSet const& basic, bool video)
{
    Settings settings;
    bool const sized = video && candidate[Property::Width] && candidate[Property::Height];
    if (sized)
        choose_size(candidate, basic, settings);
    for (PropertyInfo const& info : properties()) {
        std::optional<Domain> const& domain = candidate[info.property];
        if (!domain || (video ? !info.video : !info.audio))
            continue;
        if (sized && (info.property == Property::Width || info.property == Property::Height || info.property == Property::AspectRatio))
            continue;
        if (ranged(info.property)) {
            double const usual = info.property == Property::FrameRate ? candidate.native_rate : domain->max;
            settings[info.property] = within(*domain, ideal_number(basic, info.property).value_or(usual));
            continue;
        }
        if (domain->any.empty())
            continue;
        // The first of the values asked for that it can have, else the
        // first it has: the candidate's own preference.
        Choice chosen = domain->any.front();
        if (Constraint const* const c = find(basic, info.property)) {
            for (Choice const& wanted : c->ideal_of) {
                if (std::find(domain->any.begin(), domain->any.end(), wanted) != domain->any.end()) {
                    chosen = wanted;
                    break;
                }
            }
        }
        settings[info.property] = std::visit([](auto const& value) { return Setting(value); }, chosen);
    }
    return settings;
}

// The fitness distance (§11.1) between the settings and what the basic set
// calls ideal; what it requires is met already.
double distance(Settings const& settings, ConstraintSet const& basic, bool video)
{
    double sum = 0;
    for (Constraint const& c : basic) {
        PropertyInfo const& info = info_of(c.property);
        if (video ? !info.video : !info.audio)
            continue;
        std::optional<Setting> const& actual = settings[c.property];
        if (ranged(c.property)) {
            if (c.ideal)
                sum += actual ? apart(std::get<double>(*actual), *c.ideal) : 1;
        } else if (!c.ideal_of.empty()) {
            bool const met = actual && std::any_of(c.ideal_of.begin(), c.ideal_of.end(), [&](Choice const& wanted) {
                return std::visit([](auto const& value) { return Setting(value); }, wanted) == *actual;
            });
            sum += met ? 0 : 1;
        }
    }
    return sum;
}

// Between settings that fit alike, those nearest to the usual size and
// rate, taken as they come from the camera.
double unusual(Candidate const& candidate, Settings const& settings, bool video)
{
    if (!video)
        return 0;
    double const pixels = candidate.native_width * candidate.native_height;
    double const used = settings.number(Property::Width) * settings.number(Property::Height);
    return apart(settings.number(Property::Width), default_width) + apart(settings.number(Property::Height), default_height)
        + apart(settings.number(Property::FrameRate), default_rate) + (settings.text(Property::ResizeMode) == "none" ? 0 : 0.01)
        + (pixels > 0 && used <= pixels ? 0.001 * (1 - used / pixels) : 0); // no more of the camera than is used
}

}

std::array<PropertyInfo, property_count> const& properties()
{
    static constexpr std::array<PropertyInfo, property_count> all { {
        { Property::AspectRatio, "aspectRatio", PropertyType::Number, false, true },
        { Property::AutoGainControl, "autoGainControl", PropertyType::Boolean, true, false },
        { Property::ChannelCount, "channelCount", PropertyType::Integer, true, false },
        { Property::DeviceId, "deviceId", PropertyType::Text, true, true },
        { Property::EchoCancellation, "echoCancellation", PropertyType::BooleanOrText, true, false },
        { Property::FacingMode, "facingMode", PropertyType::Text, false, true },
        { Property::FrameRate, "frameRate", PropertyType::Number, false, true },
        { Property::GroupId, "groupId", PropertyType::Text, true, true },
        { Property::Height, "height", PropertyType::Integer, false, true },
        { Property::Latency, "latency", PropertyType::Number, true, false },
        { Property::NoiseSuppression, "noiseSuppression", PropertyType::Boolean, true, false },
        { Property::ResizeMode, "resizeMode", PropertyType::Text, false, true },
        { Property::SampleRate, "sampleRate", PropertyType::Integer, true, false },
        { Property::SampleSize, "sampleSize", PropertyType::Integer, true, false },
        { Property::VoiceIsolation, "voiceIsolation", PropertyType::Boolean, true, false },
        { Property::Width, "width", PropertyType::Integer, false, true },
    } };
    return all;
}

PropertyInfo const& info_of(Property p) { return properties()[static_cast<std::size_t>(p)]; }

double Settings::number(Property p, double otherwise) const
{
    std::optional<Setting> const& value = (*this)[p];
    return value && std::holds_alternative<double>(*value) ? std::get<double>(*value) : otherwise;
}

std::string Settings::text(Property p) const
{
    std::optional<Setting> const& value = (*this)[p];
    return value && std::holds_alternative<std::string>(*value) ? std::get<std::string>(*value) : std::string();
}

bool Settings::yes(Property p) const
{
    std::optional<Setting> const& value = (*this)[p];
    return value && std::holds_alternative<bool>(*value) && std::get<bool>(*value);
}

Selection select_settings(std::vector<Candidate> const& candidates, Constraints const& constraints, bool video)
{
    Selection selection;
    // Steps 3 and 4: the candidates that can meet what is required, each
    // narrowed to the ways in which it does.
    std::vector<std::pair<std::size_t, Candidate>> able;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        Candidate candidate = candidates[i];
        std::optional<Property> const failed = apply_set(candidate, constraints.basic, false, video);
        if (!failed)
            able.emplace_back(i, std::move(candidate));
        else if (selection.failed.empty())
            selection.failed = info_of(*failed).name;
    }
    if (able.empty())
        return selection;
    selection.failed.clear();
    // Step 5: each advanced set in turn, kept by those that can meet it, or
    // passed over when none can.
    for (ConstraintSet const& set : constraints.advanced) {
        std::vector<std::pair<std::size_t, Candidate>> still;
        for (auto const& [index, candidate] : able) {
            Candidate narrowed = candidate;
            if (!apply_set(narrowed, set, true, video))
                still.emplace_back(index, std::move(narrowed));
        }
        if (!still.empty())
            able = std::move(still);
    }
    // Step 6: the nearest to what was called ideal, and of those the most usual.
    std::pair<double, double> best { std::numeric_limits<double>::infinity(), 0 };
    for (auto const& [index, candidate] : able) {
        Settings settings = choose(candidate, constraints.basic, video);
        std::pair<double, double> const fit { distance(settings, constraints.basic, video), unusual(candidate, settings, video) };
        if (selection.candidate && !(fit < best))
            continue;
        best = fit;
        selection.candidate = index;
        selection.settings = std::move(settings);
    }
    return selection;
}

}
