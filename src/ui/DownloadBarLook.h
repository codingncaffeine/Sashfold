#pragma once

// What a download's bar looks like, as data: what fills it, what flies about
// in it, how it finishes, its colors, and pictures where it has some. The
// bars that come with the browser, a theme's own and the reader's own are all
// written this way, and ui/DownloadBar.h draws every one of them from it.
//
// A bar of the reader's own is a file in the profile's download-bars folder,
// <name>.json, or a folder <name> there with a bar.json in it. What a file
// names, pictures too, stands beside it. Like a theme it is data, never code:
// a part of it that is wrong is reported by name and left as it was.

#include "core/AnimatedImage.h"
#include "core/Bitmap.h"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold {
class JsonValue;
}

namespace sashfold::ui {

// The colors a bar is drawn in, from the depths of the fill to its glints.
struct DownloadBarColors {
    Color deep;
    Color middle;
    Color bright;
    Color glint;

    template<typename Wire> void fields(Wire& wire) { wire(deep, middle, bright, glint); }
    friend bool operator==(DownloadBarColors const&, DownloadBarColors const&) = default;
};
// What a bar that names no colors is drawn in.
DownloadBarColors download_bar_colors_of(Color accent);

struct DownloadBarLook {
    enum class Fill : std::uint8_t {
        Plain, // a slow sheen
        Liquid, // swirls
        Ice,
        Flames,
        Electric, // arcs
        Nebula,
        Cord, // a fuse, glowing where it burns
        Blocks, // squares that click into place
        Lava, // a crust with glowing cracks
        Waves,
        Beam, // light with pulses in it
        Code, // characters that fall
        Warp, // stars drawn out into lines
        Bands, // the four colors, one into the next
        Potion, // a liquid that goes through the four colors
        Lights, // a string of bulbs
    };
    enum class Particles : std::uint8_t { None, Bubbles, Snow, Glitter, Embers, Sparks, Stars, Leaves, Petals, Bats };
    enum class Finish : std::uint8_t { None, Splash, Snow, Glitter, Embers, Sparks, Fireworks, Confetti, Leaves, Petals, Bats };
    // What a picture is for: laid along the fill, or standing at its end
    // while the download does this or that.
    enum Picture : std::uint8_t { FillPicture, Moving, Slow, Paused, Finished, Failed, PictureCount };

    Fill fill = Fill::Plain;
    Particles particles = Particles::None;
    Finish finish = Finish::None;
    std::optional<DownloadBarColors> colors; // none: made from the theme's accent
    float amount = 1; // of particles, 0 to 3
    float pace = 1; // 0.1 to 3
    std::array<std::string, PictureCount> pictures {}; // files; empty: none
    int picture_height = 28; // of the ones that stand at the fill's end, in CSS px

    bool has_pictures() const;

    template<typename Wire> void fields(Wire& wire)
    {
        wire.word(fill, Fill::Lights);
        wire.word(particles, Particles::Bats);
        wire.word(finish, Finish::Bats);
        wire(colors, amount, pace, pictures, picture_height);
    }
    friend bool operator==(DownloadBarLook const&, DownloadBarLook const&) = default;
};

// The bars that come with the browser.
struct BuiltinDownloadBar {
    std::string_view id;
    std::string_view title;
    DownloadBarLook look;
};
std::span<BuiltinDownloadBar const> builtin_download_bars();
BuiltinDownloadBar const* builtin_download_bar(std::string_view id);

// A bar as a theme's "download-bar" or a file of its own writes it: the id of
// a built-in one, or an object. `where` names it in the problems. Its
// pictures' paths are as written.
DownloadBarLook read_download_bar(JsonValue const& value, std::string const& where, std::vector<std::string>* problems);
// The paths it names, against the folder its file is in.
void place_download_bar(DownloadBarLook& look, std::string const& folder);
// The same as a file, with everything it can say spelled out.
std::string download_bar_json(std::string_view name, DownloadBarLook const& look, DownloadBarColors const& colors);

// One of the reader's own.
struct OwnDownloadBar {
    std::string id; // its file's name without .json, or its folder's
    std::string title;
    DownloadBarLook look;
    std::vector<std::string> problems;
};
bool is_download_bar_id(std::string_view id);
std::optional<OwnDownloadBar> load_own_download_bar(std::string const& folder, std::string_view id);
std::vector<OwnDownloadBar> own_download_bars(std::string const& folder);
// A copy of a bar written into the folder for the reader to change; its id,
// or nothing and why not.
std::optional<std::string> write_own_download_bar(std::string const& folder, std::string_view like, DownloadBarLook const& look,
    DownloadBarColors const& colors, std::string& why_not);
// Takes one's file away, or its folder's bar.json with the folder where
// nothing else is left in it.
bool remove_own_download_bar(std::string const& folder, std::string_view id);

// The pictures of a bar, read and playing.
class DownloadBarPictures {
public:
    static constexpr std::uintmax_t most_bytes = 4u * 1024u * 1024u;
    static constexpr int most_side = 1024;

    void load(DownloadBarLook const& look, std::vector<std::string>* problems);
    // Brought to a moment of the caller's clock, still ones and `still` ones
    // aside; true when a picture changed.
    bool advance(double now_ms, bool still);
    // As it stands now; a mood that has none of its own takes the nearest.
    Bitmap const* at(DownloadBarLook::Picture which) const;
    bool any_at_end() const;
    bool any_moving() const;
    // Goes up with every picture that changes: whoever draws them tells by it
    // whether there is something new.
    std::uint64_t turns() const { return m_turns; }

private:
    struct One {
        std::optional<Bitmap> still;
        std::unique_ptr<AnimatedImage> moving;
        double next_at = -1;
    };
    std::array<One, DownloadBarLook::PictureCount> m_all;
    std::uint64_t m_turns = 0;
};

// Everything a bar is drawn from. Made of files, so it is made on a thread
// of its own.
struct DownloadBarKit {
    DownloadBarLook look;
    DownloadBarPictures pictures;
    std::vector<std::string> problems;
};
// For the "download-animation" setting: "theme" (the theme's own, or the
// usual one where it has none), a built-in one's id, "file:" and the id of one
// of the reader's own, or "none".
inline constexpr std::string_view own_download_bar_prefix = "file:";
std::shared_ptr<DownloadBarKit> make_download_bar_kit(std::string const& chosen, std::optional<DownloadBarLook> const& themes,
    std::string const& folder);
// The bar's name, as the settings show it.
std::string download_bar_title(std::string const& chosen);

}
