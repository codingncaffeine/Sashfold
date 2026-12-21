#pragma once

// A length, a percentage, a mix of the two or a content size, as a computed
// style keeps the values only layout can finish.

#include <cstdint>

namespace sashfold::css {

struct LengthPercent {
    enum class Kind : std::uint8_t {
        Auto,
        Px,
        Percent, // value holds 0-100
        Calc, // value holds the pixels, percent the percentage: calc(100% - 20px)
        Math, // an expression only layout can work: min(100%, 500px) (LengthMath.h)
        // The content-based sizes of css-sizing-3 §5, written only on the
        // size properties and flex-basis: the box at its narrowest, the box
        // on one line however wide that is, and the larger of its narrowest
        // and the room it has — but no wider than one line wants.
        MinContent,
        MaxContent,
        FitContent,
    };
    Kind kind = Kind::Px;
    float value = 0;
    float percent = 0; // Calc only
    std::uint32_t expression = 0; // Math only

    static constexpr LengthPercent auto_value() { return { Kind::Auto, 0, 0 }; }
    static constexpr LengthPercent math(std::uint32_t expression) { return { Kind::Math, 0, 0, expression }; }
    static constexpr LengthPercent px(float value) { return { Kind::Px, value, 0 }; }
    static constexpr LengthPercent percent_of(float value) { return { Kind::Percent, value, 0 }; }
    static constexpr LengthPercent content(Kind kind) { return { kind, 0, 0 }; }
    static constexpr LengthPercent calc(float px, float percent)
    {
        if (percent == 0)
            return { Kind::Px, px, 0 };
        if (px == 0)
            return { Kind::Percent, percent, 0 };
        return { Kind::Calc, px, percent };
    }
    bool is_content_size() const
    {
        return kind == Kind::MinContent || kind == Kind::MaxContent || kind == Kind::FitContent;
    }
    // Whether what it comes to depends on what percentages are taken of.
    bool has_percent() const
    {
        return kind == Kind::Percent || kind == Kind::Math || (kind == Kind::Calc && percent != 0);
    }
    // A content keyword sizes a box from its own content, which only the
    // places holding those measures can do. Everywhere else it reads as
    // auto — which is what the engine did with the whole declaration before
    // it read the keywords at all, so a site not yet taught loses nothing.
    bool is_auto() const { return kind == Kind::Auto || is_content_size(); }
    bool operator==(LengthPercent const&) const = default;
};

}
