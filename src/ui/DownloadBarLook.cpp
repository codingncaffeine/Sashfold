#include "ui/DownloadBarLook.h"

#include "core/Json.h"
#include "platform/ReadFile.h"
#include "ui/PageImages.h"
#include "ui/Theme.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace sashfold::ui {

namespace {

using Look = DownloadBarLook;
using Fill = Look::Fill;
using Particles = Look::Particles;
using Finish = Look::Finish;

template<typename T>
struct Word {
    std::string_view word;
    T value;
};

constexpr Word<Fill> fills[] = {
    { "plain", Fill::Plain },
    { "liquid", Fill::Liquid },
    { "ice", Fill::Ice },
    { "flames", Fill::Flames },
    { "electric", Fill::Electric },
    { "nebula", Fill::Nebula },
    { "cord", Fill::Cord },
    { "blocks", Fill::Blocks },
    { "lava", Fill::Lava },
    { "waves", Fill::Waves },
    { "beam", Fill::Beam },
    { "code", Fill::Code },
    { "warp", Fill::Warp },
    { "bands", Fill::Bands },
    { "potion", Fill::Potion },
    { "lights", Fill::Lights },
};
constexpr Word<Particles> particle_words[] = {
    { "none", Particles::None },
    { "bubbles", Particles::Bubbles },
    { "snow", Particles::Snow },
    { "glitter", Particles::Glitter },
    { "embers", Particles::Embers },
    { "sparks", Particles::Sparks },
    { "stars", Particles::Stars },
    { "leaves", Particles::Leaves },
    { "petals", Particles::Petals },
    { "bats", Particles::Bats },
};
constexpr Word<Finish> finishes[] = {
    { "none", Finish::None },
    { "splash", Finish::Splash },
    { "snow", Finish::Snow },
    { "glitter", Finish::Glitter },
    { "embers", Finish::Embers },
    { "sparks", Finish::Sparks },
    { "fireworks", Finish::Fireworks },
    { "confetti", Finish::Confetti },
    { "leaves", Finish::Leaves },
    { "petals", Finish::Petals },
    { "bats", Finish::Bats },
};
constexpr Word<Look::Picture> picture_words[] = {
    { "fill", Look::FillPicture },
    { "moving", Look::Moving },
    { "slow", Look::Slow },
    { "paused", Look::Paused },
    { "finished", Look::Finished },
    { "failed", Look::Failed },
};
constexpr Word<Color DownloadBarColors::*> color_words[] = {
    { "deep", &DownloadBarColors::deep },
    { "middle", &DownloadBarColors::middle },
    { "bright", &DownloadBarColors::bright },
    { "glint", &DownloadBarColors::glint },
};

template<typename T, std::size_t N>
std::string_view word_of(Word<T> const (&words)[N], T value)
{
    for (Word<T> const& one : words) {
        if (one.value == value)
            return one.word;
    }
    return words[0].word;
}

constexpr Color hex(std::uint32_t rgb)
{
    return Color::rgb(static_cast<std::uint8_t>(rgb >> 16), static_cast<std::uint8_t>(rgb >> 8), static_cast<std::uint8_t>(rgb));
}

Look look(Fill fill, Particles particles, Finish finish, std::uint32_t deep, std::uint32_t middle, std::uint32_t bright, std::uint32_t glint)
{
    Look made;
    made.fill = fill;
    made.particles = particles;
    made.finish = finish;
    made.colors = DownloadBarColors { hex(deep), hex(middle), hex(bright), hex(glint) };
    return made;
}

std::string hex_text(Color color)
{
    char text[10];
    std::snprintf(text, sizeof text, "#%02x%02x%02x", static_cast<unsigned>(color.r), static_cast<unsigned>(color.g), static_cast<unsigned>(color.b));
    return text;
}

std::string json_text(std::string_view text)
{
    std::string out = "\"";
    for (char const c : text) {
        if (c == '"' || c == '\\')
            out += '\\';
        if (static_cast<unsigned char>(c) >= 0x20)
            out += c;
    }
    return out + "\"";
}

std::filesystem::path path_of(std::string_view utf8)
{
    return std::filesystem::path(std::u8string(utf8.begin(), utf8.end()));
}

std::string text_of(std::filesystem::path const& path)
{
    std::u8string const text = path.u8string();
    return std::string(text.begin(), text.end());
}

}

DownloadBarColors download_bar_colors_of(Color accent)
{
    auto const towards = [accent](int white_or_black, int percent) {
        auto const one = [&](std::uint8_t from) { return static_cast<std::uint8_t>(from + (white_or_black - from) * percent / 100); };
        return Color::rgb(one(accent.r), one(accent.g), one(accent.b));
    };
    return { towards(0, 25), accent, towards(255, 35), towards(255, 80) };
}

bool DownloadBarLook::has_pictures() const
{
    return std::ranges::any_of(pictures, [](std::string const& one) { return !one.empty(); });
}

std::span<BuiltinDownloadBar const> builtin_download_bars()
{
    static std::vector<BuiltinDownloadBar> const all = [] {
        std::vector<BuiltinDownloadBar> bars {
            { "ooze", "Ooze", look(Fill::Liquid, Particles::Bubbles, Finish::Splash, 0x054a1c, 0x168f36, 0x6df25c, 0xe2ffc8) },
            { "snow", "Snow", look(Fill::Ice, Particles::Snow, Finish::Snow, 0x1f6d9c, 0x4aa6d0, 0xa8e4fa, 0xffffff) },
            { "fire", "Fire", look(Fill::Flames, Particles::Embers, Finish::Embers, 0x6b1206, 0xd8380c, 0xffa21f, 0xfff0a6) },
            { "electric", "Electric", look(Fill::Electric, Particles::Sparks, Finish::Sparks, 0x0b1650, 0x2348c8, 0x62b6ff, 0xf1fbff) },
            { "galaxy", "Galaxy", look(Fill::Nebula, Particles::Stars, Finish::Glitter, 0x150b3c, 0x45209a, 0xb455e8, 0xf3e6ff) },
            { "fuse", "Lit fuse", look(Fill::Cord, Particles::Sparks, Finish::Fireworks, 0x3d2a1c, 0x8a6138, 0xff9b2e, 0xfff3c4) },
            { "blocks", "Retro blocks", look(Fill::Blocks, Particles::None, Finish::Confetti, 0x2b3fc4, 0xd6336c, 0xf7b928, 0x4fd8c4) },
            { "lava", "Lava", look(Fill::Lava, Particles::Embers, Finish::Embers, 0x2a0f0c, 0x7c1c0c, 0xff6a14, 0xffe08a) },
            { "ocean", "Ocean", look(Fill::Waves, Particles::Bubbles, Finish::Splash, 0x06365f, 0x0f6fa8, 0x3fc3dc, 0xf0fdff) },
            { "plasma", "Plasma", look(Fill::Beam, Particles::Glitter, Finish::Sparks, 0x3a0650, 0xa016b8, 0xff4fd2, 0xffe9fb) },
            { "code", "Code rain", look(Fill::Code, Particles::None, Finish::Glitter, 0x03210c, 0x0a6b26, 0x2fe05a, 0xdcffe2) },
            { "warp", "Warp speed", look(Fill::Warp, Particles::None, Finish::Glitter, 0x070b24, 0x26408f, 0x8fc0ff, 0xffffff) },
            { "rainbow", "Rainbow", look(Fill::Bands, Particles::Glitter, Finish::Confetti, 0xe8384f, 0xf7a823, 0x35b85a, 0x3f7de8) },
            { "potion", "Potion", look(Fill::Potion, Particles::Bubbles, Finish::Glitter, 0x7a2bd0, 0xd02b8e, 0x2b8fd0, 0x22b58a) },
            { "halloween", "Halloween", look(Fill::Liquid, Particles::Bats, Finish::Bats, 0x3b0d5c, 0x7a2aa8, 0xff8a1c, 0xffd9a0) },
            { "autumn", "Autumn", look(Fill::Plain, Particles::Leaves, Finish::Leaves, 0x6e2f12, 0xb5561c, 0xe8972c, 0xffdf9a) },
            { "blossom", "Cherry blossom", look(Fill::Ice, Particles::Petals, Finish::Petals, 0xb04a78, 0xdd7fa6, 0xffc2d8, 0xffffff) },
            { "holiday", "Holiday lights", look(Fill::Lights, Particles::None, Finish::Snow, 0xe03a3a, 0x2fae55, 0xf5b82e, 0x4a8cf0) },
            { "plain", "Simple", {} },
        };
        return bars;
    }();
    return all;
}

BuiltinDownloadBar const* builtin_download_bar(std::string_view id)
{
    auto const all = builtin_download_bars();
    auto const found = std::ranges::find(all, id, &BuiltinDownloadBar::id);
    return found == all.end() ? nullptr : &*found;
}

DownloadBarLook read_download_bar(JsonValue const& value, std::string const& where, std::vector<std::string>* problems)
{
    auto const report = [&](std::string const& key, std::string const& what) {
        if (problems)
            problems->push_back(where + (key.empty() ? "" : "." + key) + ": " + what);
    };
    auto const builtin = [&](JsonValue const& named, std::string const& key) -> std::optional<Look> {
        BuiltinDownloadBar const* const found = named.is_string() ? builtin_download_bar(named.as_string()) : nullptr;
        if (found)
            return found->look;
        std::string known;
        for (BuiltinDownloadBar const& one : builtin_download_bars())
            known += (known.empty() ? "" : ", ") + std::string(one.id);
        report(key, "expected one of " + known);
        return std::nullopt;
    };
    if (value.is_string())
        return builtin(value, {}).value_or(Look {});
    Look made;
    if (!value.is_object()) {
        report({}, "expected a bar's name or an object");
        return made;
    }
    // (First, wherever it stands: the rest is said over it.)
    if (JsonValue const* const like = value.get("like"))
        made = builtin(*like, "like").value_or(made);
    auto const worded = [&](auto const& words, std::string const& key, JsonValue const& said, auto& into) {
        std::string known;
        for (auto const& one : words) {
            if (said.is_string() && said.as_string() == one.word) {
                into = one.value;
                return;
            }
            known += (known.empty() ? "" : ", ") + std::string(one.word);
        }
        report(key, "expected one of " + known);
    };
    auto const number = [&](std::string const& key, JsonValue const& said, double low, double high, auto& into) {
        if (said.is_number() && said.as_number() >= low && said.as_number() <= high) {
            into = static_cast<std::remove_reference_t<decltype(into)>>(said.as_number());
            return;
        }
        char range[64];
        std::snprintf(range, sizeof range, "expected a number from %g to %g", low, high);
        report(key, range);
    };
    for (auto const& [key, member] : value.as_object()) {
        if (key == "like" || key == "name")
            continue;
        if (key == "fill") {
            worded(fills, key, member, made.fill);
        } else if (key == "particles") {
            worded(particle_words, key, member, made.particles);
        } else if (key == "finish") {
            worded(finishes, key, member, made.finish);
        } else if (key == "amount") {
            number(key, member, 0, 3, made.amount);
        } else if (key == "pace") {
            number(key, member, 0.1, 3, made.pace);
        } else if (key == "colors") {
            if (!member.is_object()) {
                report(key, "expected an object with deep, middle, bright and glint");
                continue;
            }
            // One that names some of them takes the rest from what it is like,
            // or from the middle one.
            std::optional<Color> middle;
            if (JsonValue const* const said = member.get("middle"); said && said->is_string())
                middle = parse_theme_color(said->as_string());
            DownloadBarColors colors = made.colors.value_or(download_bar_colors_of(middle.value_or(Theme {}.accent)));
            for (auto const& [name, said] : member.as_object()) {
                auto const known = std::ranges::find(color_words, name, &Word<Color DownloadBarColors::*>::word);
                std::optional<Color> const color = said.is_string() ? parse_theme_color(said.as_string()) : std::nullopt;
                if (known == std::end(color_words))
                    report("colors." + name, "unknown token");
                else if (!color)
                    report("colors." + name, "expected a color like \"#rrggbb\"");
                else
                    colors.*(known->value) = Color::rgb(color->r, color->g, color->b);
            }
            made.colors = colors;
        } else if (key == "pictures") {
            if (!member.is_object()) {
                report(key, "expected an object");
                continue;
            }
            for (auto const& [name, said] : member.as_object()) {
                if (name == "height") {
                    number("pictures.height", said, 12, 64, made.picture_height);
                    continue;
                }
                auto const known = std::ranges::find(picture_words, name, &Word<Look::Picture>::word);
                if (known == std::end(picture_words))
                    report("pictures." + name, "unknown token");
                else if (!said.is_string())
                    report("pictures." + name, "expected a file path");
                else
                    made.pictures[known->value] = said.as_string();
            }
        } else {
            report(key, "unknown token");
        }
    }
    return made;
}

void place_download_bar(DownloadBarLook& look, std::string const& folder)
{
    for (std::string& picture : look.pictures) {
        if (picture.empty())
            continue;
        std::filesystem::path const named = path_of(picture);
        if (named.is_relative())
            picture = text_of((path_of(folder) / named).lexically_normal());
    }
}

std::string download_bar_json(std::string_view name, DownloadBarLook const& look, DownloadBarColors const& colors)
{
    char numbers[96];
    std::snprintf(numbers, sizeof numbers, "  \"amount\": %g,\n  \"pace\": %g,\n", static_cast<double>(look.amount), static_cast<double>(look.pace));
    std::string out = "{\n  \"name\": " + json_text(name) + ",\n  \"fill\": " + json_text(word_of(fills, look.fill)) + ",\n  \"particles\": "
        + json_text(word_of(particle_words, look.particles)) + ",\n  \"finish\": " + json_text(word_of(finishes, look.finish)) + ",\n" + numbers
        + "  \"colors\": {\n";
    DownloadBarColors const shown = look.colors.value_or(colors);
    for (auto const& one : color_words)
        out += "    " + json_text(one.word) + ": " + json_text(hex_text(shown.*(one.value))) + (&one == std::end(color_words) - 1 ? "\n" : ",\n");
    out += "  },\n  \"pictures\": {\n";
    for (auto const& one : picture_words)
        out += "    " + json_text(one.word) + ": " + json_text(look.pictures[one.value]) + ",\n";
    return out + "    \"height\": " + std::to_string(look.picture_height) + "\n  }\n}\n";
}

bool is_download_bar_id(std::string_view id)
{
    // A file's name and nothing that leads anywhere else.
    return !id.empty() && id.size() <= 80 && id.front() != '.' && std::ranges::none_of(id, [](char const c) {
        auto const byte = static_cast<unsigned char>(c);
        return byte < 0x20 || byte == 0x7f || c == '/' || c == '\\' || c == ':';
    });
}

std::optional<OwnDownloadBar> load_own_download_bar(std::string const& folder, std::string_view id)
{
    if (folder.empty() || !is_download_bar_id(id))
        return std::nullopt;
    std::error_code error;
    std::filesystem::path file = path_of(folder) / path_of(std::string(id) + ".json");
    if (!std::filesystem::is_regular_file(file, error))
        file = path_of(folder) / path_of(id) / "bar.json";
    std::optional<std::string> const text = platform::read_file(file, 256u * 1024u);
    if (!text)
        return std::nullopt;
    OwnDownloadBar own;
    own.id = std::string(id);
    own.title = own.id;
    std::optional<JsonValue> const root = JsonValue::parse(*text);
    if (!root || !root->is_object()) {
        own.problems.push_back(text_of(file.filename()) + ": not a JSON object");
        return own;
    }
    if (JsonValue const* const name = root->get("name"); name && name->is_string() && !name->as_string().empty())
        own.title = name->as_string().substr(0, 80);
    own.look = read_download_bar(*root, text_of(file.filename()), &own.problems);
    place_download_bar(own.look, text_of(file.parent_path()));
    return own;
}

std::vector<OwnDownloadBar> own_download_bars(std::string const& folder)
{
    std::vector<OwnDownloadBar> all;
    if (folder.empty())
        return all;
    std::vector<std::string> ids;
    std::error_code error;
    for (std::filesystem::directory_iterator it(path_of(folder), error), end; !error && it != end && ids.size() < 200; it.increment(error)) {
        std::error_code unread;
        if (it->path().extension() == ".json" && it->is_regular_file(unread))
            ids.push_back(text_of(it->path().stem()));
        else if (std::filesystem::is_regular_file(it->path() / "bar.json", unread))
            ids.push_back(text_of(it->path().filename()));
    }
    std::ranges::sort(ids);
    ids.erase(std::ranges::unique(ids).begin(), ids.end());
    for (std::string const& id : ids) {
        if (std::optional<OwnDownloadBar> own = load_own_download_bar(folder, id))
            all.push_back(std::move(*own));
    }
    return all;
}

std::optional<std::string> write_own_download_bar(std::string const& folder, std::string_view like, DownloadBarLook const& look,
    DownloadBarColors const& colors, std::string& why_not)
{
    if (folder.empty()) {
        why_not = "This run has no profile folder to keep a bar in.";
        return std::nullopt;
    }
    std::error_code error;
    std::filesystem::create_directories(path_of(folder), error);
    for (int number = 1; number < 1000; ++number) {
        std::string const id = "my-bar" + (number == 1 ? std::string() : "-" + std::to_string(number));
        std::filesystem::path const file = path_of(folder) / (id + ".json");
        if (std::filesystem::exists(file, error) || std::filesystem::exists(path_of(folder) / id, error))
            continue;
        std::ofstream out(file, std::ios::binary);
        out << download_bar_json("My " + std::string(like) + (number == 1 ? "" : " " + std::to_string(number)), look, colors);
        out.close();
        if (!out) {
            why_not = "The file " + text_of(file) + " could not be written.";
            return std::nullopt;
        }
        return id;
    }
    why_not = "There are too many bars in the folder already.";
    return std::nullopt;
}

bool remove_own_download_bar(std::string const& folder, std::string_view id)
{
    if (folder.empty() || !is_download_bar_id(id))
        return false;
    std::error_code error;
    if (std::filesystem::remove(path_of(folder) / path_of(std::string(id) + ".json"), error))
        return true;
    std::filesystem::path const own = path_of(folder) / path_of(id);
    bool const gone = std::filesystem::remove(own / "bar.json", error);
    std::error_code left;
    std::filesystem::remove(own, left); // (its pictures, where it has some, are the reader's files and stay)
    return gone;
}

void DownloadBarPictures::load(DownloadBarLook const& look, std::vector<std::string>* problems)
{
    for (auto const& [word, which] : picture_words) {
        std::string const& path = look.pictures[which];
        m_all[which] = One {};
        if (path.empty())
            continue;
        auto const report = [&, word = word](std::string const& what) {
            if (problems)
                problems->push_back("pictures." + std::string(word) + ": " + what + ": " + path);
        };
        std::optional<std::string> const read = platform::read_file(path_of(path), most_bytes);
        if (!read) {
            report("cannot be read, or is larger than 4 MB");
            continue;
        }
        std::vector<std::uint8_t> bytes(read->begin(), read->end());
        std::optional<Bitmap> decoded = decode_image_bytes(bytes);
        if (!decoded || decoded->width() <= 0 || decoded->height() <= 0) {
            report("not a picture in a format read here");
            continue;
        }
        if (decoded->width() > most_side || decoded->height() > most_side) {
            report("more than 1024 pixels wide or tall");
            continue;
        }
        if (std::optional<AnimatedImage> moving = AnimatedImage::open(std::move(bytes), static_cast<std::size_t>(most_side) * most_side))
            m_all[which].moving = std::make_unique<AnimatedImage>(std::move(*moving));
        else
            m_all[which].still = std::move(*decoded);
    }
}

bool DownloadBarPictures::advance(double now_ms, bool still)
{
    bool changed = false;
    for (One& one : m_all) {
        if (!one.moving || still || one.moving->finished())
            continue;
        if (one.next_at < 0 || now_ms < one.next_at - 60000)
            one.next_at = now_ms + one.moving->delay_ms();
        int steps = 0;
        for (; now_ms >= one.next_at && steps < 8 && one.moving->advance(); ++steps)
            one.next_at += one.moving->delay_ms();
        if (now_ms >= one.next_at)
            one.next_at = now_ms + one.moving->delay_ms();
        changed |= steps > 0;
    }
    m_turns += changed;
    return changed;
}

Bitmap const* DownloadBarPictures::at(DownloadBarLook::Picture which) const
{
    auto const own = [this](Look::Picture one) -> Bitmap const* {
        One const& held = m_all[one];
        return held.moving ? &held.moving->canvas() : held.still ? &*held.still : nullptr;
    };
    if (which == Look::FillPicture)
        return own(which);
    if (Bitmap const* const exact = own(which))
        return exact;
    if (which == Look::Failed) {
        if (Bitmap const* const paused = own(Look::Paused))
            return paused;
    }
    return own(Look::Moving);
}

bool DownloadBarPictures::any_at_end() const { return at(Look::Moving) || at(Look::Slow) || at(Look::Paused) || at(Look::Finished) || at(Look::Failed); }

bool DownloadBarPictures::any_moving() const
{
    return std::ranges::any_of(m_all, [](One const& one) { return one.moving && !one.moving->finished(); });
}

std::shared_ptr<DownloadBarKit> make_download_bar_kit(std::string const& chosen, std::optional<DownloadBarLook> const& themes, std::string const& folder)
{
    auto kit = std::make_shared<DownloadBarKit>();
    kit->look = themes.value_or(builtin_download_bar("ooze")->look);
    if (BuiltinDownloadBar const* const builtin = builtin_download_bar(chosen)) {
        kit->look = builtin->look;
    } else if (chosen == "none") {
        kit->look = {};
    } else if (chosen.starts_with(own_download_bar_prefix)) {
        std::string const id = chosen.substr(own_download_bar_prefix.size());
        if (std::optional<OwnDownloadBar> own = load_own_download_bar(folder, id)) {
            kit->look = std::move(own->look);
            kit->problems = std::move(own->problems);
        } else {
            kit->problems.push_back("There is no bar called " + id + " in the download bars folder.");
        }
    }
    if (kit->look.has_pictures())
        kit->pictures.load(kit->look, &kit->problems);
    return kit;
}

std::string download_bar_title(std::string const& chosen)
{
    if (BuiltinDownloadBar const* const builtin = builtin_download_bar(chosen))
        return std::string(builtin->title);
    if (chosen == "none")
        return "None";
    if (chosen.starts_with(own_download_bar_prefix))
        return chosen.substr(own_download_bar_prefix.size());
    return "The theme's";
}

}
