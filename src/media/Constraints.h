#pragma once

// Constraints on what is captured (Media Capture and Streams §11, "the
// Constrainable Pattern"): what a page asks of a camera or a microphone,
// what each could give, and the choice between them — the SelectSettings
// algorithm. No page and no device is known here, only the numbers.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace sashfold::media {

// The constrainable properties this engine knows, in the order their names
// sort in: the order a dictionary's members are read in (WebIDL §3.2.17).
enum class Property : std::uint8_t {
    AspectRatio,
    AutoGainControl,
    ChannelCount,
    DeviceId,
    EchoCancellation,
    FacingMode,
    FrameRate,
    GroupId,
    Height,
    Latency,
    NoiseSuppression,
    ResizeMode,
    SampleRate,
    SampleSize,
    VoiceIsolation,
    Width,
};
inline constexpr std::size_t property_count = 16;

enum class PropertyType : std::uint8_t {
    Integer,
    Number,
    Text, // a string, or a list of them
    Boolean,
    BooleanOrText,
};

struct PropertyInfo {
    Property property;
    std::string_view name;
    PropertyType type;
    bool audio;
    bool video;
};
std::array<PropertyInfo, property_count> const& properties();
PropertyInfo const& info_of(Property);

using Choice = std::variant<bool, std::string>;
using Setting = std::variant<double, bool, std::string>;

// One member of a constraint set. A bare value (`width: 640`) is ideal in
// the basic set and exact in an advanced one; it is kept as an ideal here,
// marked `bare`. A list with nothing in it constrains nothing.
struct Constraint {
    Property property = Property::Width;
    bool bare = false;
    std::optional<double> min;
    std::optional<double> max;
    std::optional<double> exact;
    std::optional<double> ideal;
    std::vector<Choice> exact_of;
    std::vector<Choice> ideal_of;
    // Written as a list, so that the page reads back what it wrote.
    bool exact_list = false;
    bool ideal_list = false;
};
using ConstraintSet = std::vector<Constraint>;

struct Constraints {
    ConstraintSet basic;
    std::vector<ConstraintSet> advanced;
};

// What one property of a candidate may be: anything in a range, or one of
// some values.
struct Domain {
    double min = 0;
    double max = 0;
    std::vector<Choice> any;
    friend bool operator==(Domain const&, Domain const&) = default;
};

struct Settings {
    std::array<std::optional<Setting>, property_count> values;
    std::optional<Setting>& operator[](Property p) { return values[static_cast<std::size_t>(p)]; }
    std::optional<Setting> const& operator[](Property p) const { return values[static_cast<std::size_t>(p)]; }
    double number(Property p, double otherwise = 0) const;
    std::string text(Property p) const;
    bool yes(Property p) const;
};

// A device in one of the ways it can run.
struct Candidate {
    std::array<std::optional<Domain>, property_count> domains;
    std::optional<Domain>& operator[](Property p) { return domains[static_cast<std::size_t>(p)]; }
    std::optional<Domain> const& operator[](Property p) const { return domains[static_cast<std::size_t>(p)]; }
    // What it gives when nobody asks for anything else (its own size and rate).
    double native_width = 0;
    double native_height = 0;
    double native_rate = 0;
    std::size_t device = 0; // the caller's own
    std::size_t mode = 0;
};

struct Selection {
    std::optional<std::size_t> candidate; // none when nothing satisfies what is required
    Settings settings;
    std::string failed; // the name of a constraint that could not be met
};

// The SelectSettings algorithm. Candidates earlier in the list win a tie.
Selection select_settings(std::vector<Candidate> const& candidates, Constraints const& constraints, bool video);

}
