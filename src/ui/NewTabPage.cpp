#include "ui/NewTabPage.h"

#include "ui/InternalPages.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <utility>

namespace sashfold::ui {

std::vector<WallpaperSet> const& wallpaper_sets()
{
    static std::vector<WallpaperSet> const sets { { "bluebird", "Bluebirds", "Bluebird" }, { "abstract", "Abstract", "Abstract" } };
    return sets;
}

std::string_view wallpaper_set_of(std::string_view name)
{
    for (WallpaperSet const& set : wallpaper_sets()) {
        if (name.size() > set.key.size() && name.starts_with(set.key) && name[set.key.size()] == '-')
            return set.key;
    }
    return {};
}

bool shuffles_wallpapers(std::string_view setting) { return setting == "shuffle" || setting.starts_with("shuffle-"); }

bool shuffle_takes(std::string_view setting, std::string_view name)
{
    return setting == "shuffle" || (setting.starts_with("shuffle-") && wallpaper_set_of(name) == setting.substr(8) && !wallpaper_set_of(name).empty());
}

namespace {

std::string hex(Color color)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out = "#";
    for (std::uint8_t const value : { color.r, color.g, color.b }) {
        out += digits[value >> 4];
        out += digits[value & 15];
    }
    return out;
}

// A JSON string that is also safe inside a <script> element and, once its
// quotes are escaped, inside an attribute.
std::string json_string(std::string_view text)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out = "\"";
    for (unsigned char const c : text) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '<' || c == '>' || c == '&' || c < 0x20) {
            out += "\\u00";
            out += digits[c >> 4];
            out += digits[c & 15];
        } else {
            out += static_cast<char>(c);
        }
    }
    out += '"';
    return out;
}

std::string two_digits(int value)
{
    return (value < 10 ? "0" : "") + std::to_string(value);
}

std::string greeting_for(int hour)
{
    if (hour < 5)
        return "Good night";
    if (hour < 12)
        return "Good morning";
    if (hour < 18)
        return "Good afternoon";
    if (hour < 22)
        return "Good evening";
    return "Good night";
}

// The time in figures: counting twenty-four hours, or twelve with AM and PM;
// with the seconds where they are given (-1: not).
std::string figures_of(bool twelve_hour, int hour, int minute, int second = -1)
{
    int const of_twelve = hour % 12 == 0 ? 12 : hour % 12;
    std::string figures = twelve_hour ? std::to_string(of_twelve) : two_digits(hour);
    figures += ":" + two_digits(minute);
    if (second >= 0)
        figures += ":" + two_digits(second);
    if (twelve_hour)
        figures += hour < 12 ? " AM" : " PM";
    return figures;
}

// A font family as a style sheet names it, with what stands in for it after
// it. The words CSS has for kinds of faces stand as they are.
std::string family_css(std::string const& family)
{
    if (family.empty())
        return "sans-serif";
    for (std::string_view const kind : { "sans-serif", "serif", "monospace", "cursive", "fantasy", "system-ui" }) {
        if (family == kind)
            return family;
    }
    return "\"" + family + "\", sans-serif";
}

// What the page looks like whatever its settings are; what they change are
// the variables of look_of().
constexpr std::string_view page_sheet = R"CSS(
html, body { margin: 0; height: 100% }
body { background-color: var(--ground); color: var(--text); font-family: var(--font); overflow: hidden }
#back { position: absolute; left: 0; top: 0; right: 0; bottom: 0; overflow: hidden }
.bg { position: absolute; left: var(--spill); top: var(--spill); right: var(--spill); bottom: var(--spill); background-size: cover; background-position: center; background-repeat: no-repeat }
#b1 { opacity: 0 }
video.bg { width: calc(100% - 2 * var(--spill)); height: calc(100% - 2 * var(--spill)); object-fit: cover }
.scrim { position: absolute; left: 0; top: 0; right: 0; bottom: 0 }
#front { position: absolute; left: 0; top: 0; right: 0; bottom: 0; display: flex }
#stage { flex: 1 1 0; min-width: 0; min-height: 0; display: flex; flex-direction: column }
#widgets { flex: none; box-sizing: border-box; display: flex; padding: 20px }
#widgets:empty { display: none }
.clock { font-family: var(--clock-font); font-size: var(--clock-size); font-weight: var(--clock-weight); letter-spacing: 2px; line-height: 1; white-space: nowrap }
.clock.ticking { font-variant-numeric: tabular-nums }
.greeting { font-size: 28px; margin-top: 18px }
.date { font-size: 16px; color: var(--muted); margin-top: 8px }
.zones { display: flex; flex-wrap: wrap; margin: 26px -18px 0 -18px }
.zone { margin: 0 18px }
.zone .zt { font-family: var(--clock-font); font-size: 28px; font-weight: var(--clock-weight); line-height: 1.2 }
.zone .zn { font-size: 14px; margin-top: 2px }
.zone .zd { font-size: 12px; color: var(--muted); min-height: 15px }
.face { position: relative; width: calc(22 * var(--u)); height: calc(22 * var(--u)); box-sizing: border-box; border: calc(0.4 * var(--u)) solid var(--text); border-radius: 50%; font-family: var(--clock-font); font-weight: var(--clock-weight) }
.face.minimal { border-color: transparent; background-color: rgba(127, 127, 127, 0.28) }
.mark { position: absolute; left: 50%; top: 0; width: 0; height: calc(10.6 * var(--u)); transform-origin: 0 100% }
.mark i { position: absolute; left: -1px; top: calc(0.7 * var(--u)); width: 2px; height: calc(0.8 * var(--u)); background-color: var(--muted) }
.mark.quarter i { left: -2px; width: 4px; height: calc(1.4 * var(--u)); background-color: var(--text) }
.numeral { position: absolute; width: calc(4 * var(--u)); height: calc(2.4 * var(--u)); margin: calc(-1.2 * var(--u)) 0 0 calc(-2 * var(--u)); font-size: calc(1.9 * var(--u)); line-height: calc(2.4 * var(--u)); text-align: center }
.hand { position: absolute; left: 50%; bottom: 50%; transform-origin: 50% 100%; border-radius: 3px; background-color: var(--text) }
#hh { width: calc(0.6 * var(--u)); height: calc(5.6 * var(--u)); margin-left: calc(-0.3 * var(--u)) }
#mh { width: calc(0.4 * var(--u)); height: calc(8.4 * var(--u)); margin-left: calc(-0.2 * var(--u)) }
#sh { width: 2px; height: calc(9 * var(--u)); margin-left: -1px; background-color: var(--accent) }
.pin { position: absolute; left: 50%; top: 50%; width: calc(1.2 * var(--u)); height: calc(1.2 * var(--u)); margin: calc(-0.6 * var(--u)) 0 0 calc(-0.6 * var(--u)); border-radius: 50%; background-color: var(--text) }
.face.seconds .pin { background-color: var(--accent) }
.face + .greeting { margin-top: 22px }
.search { display: flex; box-sizing: border-box; width: 520px; max-width: calc(100% - 48px); margin-top: 28px }
.search input { flex: 1 1 0; width: 0; min-width: 0; box-sizing: border-box; height: 44px; padding: 0 20px; border: 1px solid rgba(255, 255, 255, 0.35); border-radius: 22px; background-color: rgba(18, 20, 26, 0.62); color: #ffffff; font-family: var(--font); font-size: 16px }
.search input:focus { outline: none; border-color: var(--accent) }
.sites { display: flex; flex-wrap: wrap; max-width: 640px; margin-top: 24px }
.site { position: relative; width: 92px; padding: 10px 4px 8px 4px; border-radius: 10px; text-align: center }
.site:hover { background-color: rgba(127, 127, 127, 0.3) }
.site a { display: block; color: inherit; text-decoration: none; font-size: 12px }
.site .tile { display: flex; align-items: center; justify-content: center; width: 48px; height: 48px; margin: 0 auto 6px auto; border-radius: 12px; color: #ffffff; font-size: 22px; font-weight: bold; text-shadow: none; background-size: 28px 28px; background-position: center; background-repeat: no-repeat }
.site .called { display: block; overflow: hidden; text-overflow: ellipsis; white-space: nowrap }
.site button { position: absolute; right: 2px; top: 2px; width: 22px; height: 22px; padding: 0; border: 0; border-radius: 11px; background-color: rgba(18, 20, 26, 0.75); color: #ffffff; font-size: 14px; line-height: 20px; opacity: 0 }
.site:hover button, .site button:focus-visible { opacity: 1 }
.cog { position: absolute; right: 16px; top: 14px; width: 28px; height: 28px; color: var(--text); opacity: 0.6 }
.cog:hover, .cog:focus-visible { opacity: 1 }
.cog svg { display: block }
)CSS";

// The widgets' cards, which the page carries where it has any.
constexpr std::string_view card_sheet = R"CSS(
.card { flex: none; box-sizing: border-box; width: 280px; padding: 14px 16px; border-radius: 14px; background-color: var(--c-ground); color: var(--c-text); font-size: 14px; line-height: 1.4; text-align: left }
.card h4 { flex: 1 1 auto; margin: 0; font-size: 13px; font-weight: bold }
.card svg { display: block }
.card .top { display: flex; align-items: center; min-height: 24px; margin-bottom: 8px }
.card .low { display: flex; align-items: center; justify-content: space-between; margin-top: 8px; color: var(--c-muted); font-size: 12px }
.card button { margin: 0; padding: 4px 6px; border: 0; border-radius: 6px; background-color: transparent; color: var(--c-muted); font-family: var(--font); font-size: 12px; line-height: 16px }
.card button:hover { background-color: var(--c-field); color: var(--c-text) }
.card button.strong, .days b { text-shadow: none }
.card button.strong { padding: 7px 18px; border-radius: 16px; background-color: var(--accent); color: var(--c-on-accent); font-size: 14px; font-weight: bold }
.card input, .card select, .card textarea { box-sizing: border-box; width: 100%; margin: 0; padding: 7px 10px; border: 1px solid transparent; border-radius: 8px; background-color: var(--c-field); color: var(--c-text); font-family: var(--font); font-size: 14px }
.card input:focus, .card textarea:focus { outline: none; border-color: var(--accent) }
.card .top select { width: auto; max-width: 200px; margin-left: -10px; font-weight: bold; font-size: 13px }
.card .items { max-height: 236px; margin: 6px -6px 0 -6px; overflow-y: auto }
.item { display: flex; align-items: flex-start; padding: 5px 6px; border-radius: 6px }
.item:hover { background-color: var(--c-field) }
.item .words { flex: 1 1 0; min-width: 0; overflow-wrap: anywhere }
.item.done .words { color: var(--c-muted); text-decoration: line-through }
.item .box { flex: none; box-sizing: border-box; width: 18px; height: 18px; margin: 1px 9px 0 0; padding: 1px; border: 1.5px solid var(--c-muted); border-radius: 5px; color: transparent }
.item.done .box { border-color: var(--accent); background-color: var(--accent); color: var(--c-on-accent) }
.item .away { flex: none; padding: 1px 5px; font-size: 14px; opacity: 0 }
.item:hover .away, .item .away:focus-visible { opacity: 1 }
.card textarea { display: block; height: 150px; resize: none; line-height: 1.45 }
.ring { position: relative; width: 132px; height: 132px; margin: 2px auto 12px auto }
.ring .figure { position: absolute; left: 0; top: 0; width: 132px; line-height: 132px; text-align: center; font-size: 30px; font-weight: bold; font-variant-numeric: tabular-nums }
.keys { display: flex; align-items: center; justify-content: center }
.keys button { margin: 0 4px }
.days { display: flex; flex-wrap: wrap }
.days span { width: 14.28%; height: 28px; line-height: 28px; text-align: center; font-size: 13px }
.days .name { color: var(--c-muted); font-size: 11px }
.days .out { color: var(--c-muted); opacity: 0.6 }
.days b { display: block; width: 28px; margin: 0 auto; border-radius: 14px; background-color: var(--accent); color: var(--c-on-accent) }
.weather .now { display: flex; align-items: center }
.weather img { flex: none; width: 64px; height: 64px; margin: 0 12px 0 0 }
.weather .now b { display: block; font-size: 32px; line-height: 1.1 }
.weather .ahead { display: flex; justify-content: space-between; margin-top: 10px; text-align: center; font-size: 12px }
.weather .ahead img { display: block; width: 36px; height: 36px; margin: 2px auto }
.weather .ahead i { font-style: normal; color: var(--c-muted) }
.weather .low a { color: inherit }
.weather .found { margin: 6px -6px 0 -6px }
.weather .found button { display: block; width: 100%; padding: 6px; text-align: left; color: var(--c-text); font-size: 14px }
.weather .found small { display: block; color: var(--c-muted) }
.weather p { margin: 8px 0 0 0; color: var(--c-muted); font-size: 12px }
.count { font-size: 44px; font-weight: bold; line-height: 1.15 }
)CSS";

// The panel's own look, which the page carries only while it is open.
constexpr std::string_view panel_sheet = R"CSS(
.panel { position: absolute; right: 12px; top: 12px; bottom: 12px; width: 380px; max-width: calc(100% - 24px); box-sizing: border-box; border: 1px solid var(--p-line); border-radius: 14px; background-color: var(--p-ground); color: var(--p-text); font-family: sans-serif; font-size: 14px; line-height: 1.35; text-align: left; text-shadow: none; box-shadow: 0 12px 40px rgba(0, 0, 0, 0.45); display: flex; flex-direction: column; overflow: hidden }
@keyframes panel-in { from { transform: translateX(28px); opacity: 0 } to { transform: none; opacity: 1 } }
@media (prefers-reduced-motion: no-preference) { .panel.opening { animation: panel-in 0.16s ease-out } }
.panel a { color: inherit; text-decoration: none }
.panel :focus-visible { outline: 2px solid var(--p-accent); outline-offset: 2px }
.panel .head { flex: none; display: flex; align-items: center; justify-content: space-between; padding: 14px 12px 10px 20px }
.panel h2 { margin: 0; font-size: 17px; font-weight: bold }
.panel .shut { display: block; padding: 6px; border-radius: 8px; color: var(--p-muted) }
.panel .shut:hover { background-color: var(--p-field); color: var(--p-text) }
.panel svg { display: block }
.panel .tabs { flex: none; display: flex; margin: 0 14px; padding: 4px; border-radius: 10px; background-color: var(--p-field) }
.panel .tabs a { flex: 1 1 0; display: flex; flex-direction: column; align-items: center; padding: 7px 0 6px 0; border-radius: 7px; font-size: 12px; color: var(--p-muted) }
.panel .tabs svg { margin-bottom: 4px }
.panel .tabs a:hover { color: var(--p-text) }
.panel .tabs a.on { background-color: var(--p-ground); color: var(--p-text); box-shadow: 0 1px 3px rgba(0, 0, 0, 0.3) }
.panel .rows { flex: 1 1 auto; min-height: 0; overflow-x: hidden; overflow-y: auto; padding: 4px 20px 16px 20px }
.panel .foot { flex: none; display: flex; align-items: center; justify-content: space-between; padding: 12px 20px; border-top: 1px solid var(--p-line) }
.panel h3 { margin: 20px 0 6px 0; font-size: 13px; font-weight: bold }
.panel .row { display: flex; align-items: center; justify-content: space-between; min-height: 34px; margin-top: 2px }
.panel .row > span:first-child { margin-right: 12px }
.panel small { display: block; color: var(--p-muted); font-size: 12px }
.panel a.row { cursor: pointer }
.panel .switch { flex: none; position: relative; width: 36px; height: 20px; border-radius: 10px; background-color: var(--p-line) }
.panel .switch i { position: absolute; left: 3px; top: 3px; width: 14px; height: 14px; border-radius: 50%; background-color: #ffffff; transition: left 0.12s }
.panel .on > .switch { background-color: var(--p-accent) }
.panel .on > .switch i { left: 19px }
.panel .seg { flex: none; display: flex; padding: 3px; border-radius: 8px; background-color: var(--p-field) }
.panel .seg a, .panel .seg b { padding: 4px 11px; border-radius: 6px; font-weight: normal; color: var(--p-muted) }
.panel .seg a:hover { color: var(--p-text) }
.panel .seg b { background-color: var(--p-accent); color: var(--p-on-accent) }
.panel .seg.wide { margin: 8px 0 }
.panel .seg.wide a, .panel .seg.wide b { flex: 1 1 auto; padding: 5px 4px; text-align: center }
.panel .note { margin: 12px 0 0 0; padding: 9px 12px; border-radius: 8px; border: 1px solid #c4604f; background-color: rgba(196, 96, 79, 0.18) }
.panel h4 { margin: 12px 0 0 0; font-size: 12px; font-weight: normal; color: var(--p-muted) }
.panel .hint { margin: 8px 0 0 0; color: var(--p-muted); font-size: 12px }
.panel .path { margin: 10px 0 0 0; padding: 7px 10px; border-radius: 8px; background-color: var(--p-field); color: var(--p-muted); font-size: 12px; overflow-wrap: anywhere }
.panel .kinds { display: flex; flex-wrap: wrap; margin: 4px -4px 0 -4px }
.panel .kinds a { flex: 1 1 28%; box-sizing: border-box; margin: 4px; padding: 10px 4px 8px 4px; border: 1px solid var(--p-line); border-radius: 10px; font-size: 12px; color: var(--p-muted) }
.panel .kinds svg { margin: 0 auto 6px auto }
.panel .kinds a { text-align: center }
.panel .kinds a:hover { border-color: var(--p-muted); color: var(--p-text) }
.panel .kinds a.on { border-color: var(--p-accent); color: var(--p-text); box-shadow: inset 0 0 0 1px var(--p-accent) }
.panel .thumbs { display: flex; flex-wrap: wrap; margin: 6px -4px 0 -4px }
.panel .thumbs a { flex: 0 0 auto; box-sizing: border-box; width: calc(33.33% - 8px); height: 60px; margin: 4px; border: 2px solid transparent; border-radius: 8px; background-color: var(--p-field); background-size: cover; background-position: center }
.panel .thumbs a:hover { border-color: var(--p-muted) }
.panel .thumbs a.on { border-color: var(--p-accent) }
.panel .dots { display: flex; flex-wrap: wrap; align-items: center; margin: 6px -4px 0 -4px }
.panel .dots a { flex: none; box-sizing: border-box; width: 30px; height: 30px; margin: 4px; border: 1px solid var(--p-line); border-radius: 50% }
.panel .dots a:hover { border-color: var(--p-muted) }
.panel .dots a.on { border-color: var(--p-ground); box-shadow: 0 0 0 2px var(--p-accent) }
.panel .dots a.auto { width: auto; padding: 5px 12px; border-radius: 15px; font-size: 13px; line-height: 18px }
.panel .pair { display: flex }
.panel .slide { display: flex; align-items: center }
.panel .slide input { width: 150px; margin: 0; accent-color: var(--p-accent) }
.panel .slide output { width: 44px; text-align: right; color: var(--p-muted); font-size: 13px }
.panel .faces { display: flex; margin: 6px -4px 2px -4px }
.panel .faces a { flex: 1 1 0; margin: 4px; padding: 7px 0 6px 0; border: 1px solid var(--p-line); border-radius: 10px; text-align: center; font-size: 12px; color: var(--p-muted) }
.panel .faces b { display: block; font-size: 24px; font-weight: normal; line-height: 1.25; color: var(--p-text) }
.panel .faces a:hover { border-color: var(--p-muted) }
.panel .faces a.on { border-color: var(--p-accent); box-shadow: inset 0 0 0 1px var(--p-accent) }
.panel select, .panel input.text { box-sizing: border-box; width: 100%; margin: 8px 0 0 0; padding: 7px 10px; border: 1px solid var(--p-line); border-radius: 8px; background-color: var(--p-field); color: var(--p-text); font-family: sans-serif; font-size: 14px }
.panel .row select, .panel .row input.text { width: 190px; margin: 0 }
.panel input.text.hex, .panel .row input.text.hex { flex: none; width: 88px; margin: 4px; padding: 5px 8px; border-left-width: 14px; font-size: 13px }
.panel .place { flex: none; display: flex; flex-wrap: wrap; width: 96px; padding: 4px; border: 1px solid var(--p-line); border-radius: 8px; background-color: var(--p-field) }
.panel .place a { width: 32px; height: 22px; display: flex; align-items: center; justify-content: center }
.panel .place i { width: 8px; height: 8px; border-radius: 50%; background-color: var(--p-line) }
.panel .place a:hover i { background-color: var(--p-muted) }
.panel .place a.on i { width: 20px; height: 10px; border-radius: 4px; background-color: var(--p-accent) }
.panel .button, .panel button { display: inline-block; box-sizing: border-box; margin: 0; padding: 7px 14px; border: 1px solid var(--p-line); border-radius: 8px; background-color: var(--p-field); color: var(--p-text); font-family: sans-serif; font-size: 14px; line-height: 18px }
.panel .button:hover, .panel button:hover { border-color: var(--p-muted) }
.panel .button.main { border-color: var(--p-accent); background-color: var(--p-accent); color: var(--p-on-accent) }
.panel .button.quiet { border-color: transparent; background-color: transparent; padding-left: 0; color: var(--p-muted) }
.panel .button.quiet:hover { color: var(--p-text) }
.panel .under { margin-top: 10px }
.panel .widget { margin-top: 0 }
.panel .widget > .row { flex: 1 1 auto; min-height: 42px; margin: 0 }
.panel .widget > .row > span { margin: 0 }
.panel .up { flex: none; width: 24px; margin-left: 8px; padding: 4px 0; color: var(--p-muted) }
.panel .up svg { margin: 0 auto }
.panel a.up:hover { color: var(--p-text) }
.panel .minutes { color: var(--p-muted) }
.panel .row .minutes input.text { width: 58px }
.panel .plain { color: var(--p-muted) }
.panel .plain:hover { color: var(--p-text) }
.panel form { display: flex; margin: 8px 0 0 0 }
.panel form input.text { flex: 1 1 0; min-width: 0; width: 0; margin: 0 8px 0 0 }
.panel form button { flex: none }
)CSS";

// The small drawings of the panel, each on a square of 20: strokes in the
// color of the words beside them.
std::string drawing(std::string_view shape, int size = 20)
{
    std::string const across = std::to_string(size);
    return "<svg width=" + across + " height=" + across
        + " viewBox=\"0 0 20 20\" fill=none stroke=currentColor stroke-width=1.6 stroke-linecap=round stroke-linejoin=round aria-hidden=true>"
        + std::string(shape) + "</svg>";
}
constexpr std::string_view shape_picture
    = "<rect x=2.5 y=3.5 width=15 height=13 rx=2.5 /><circle cx=7 cy=8 r=1.5 /><path d=\"M3 14.5l4.2-3.8 3 2.6 3.2-3.8 4 4.6\"/>";
constexpr std::string_view shape_clock = "<circle cx=10 cy=10 r=7.5 /><path d=\"M10 5.6V10l3 2\"/>";
constexpr std::string_view shape_letters = "<path d=\"M2.5 15.5L6.8 4.5l4.3 11M4 12h5.6\"/><circle cx=14.8 cy=12.6 r=2.7 /><path d=\"M17.5 9.8v5.7\"/>";
constexpr std::string_view shape_widgets
    = "<rect x=3 y=3 width=6 height=6 rx=1.5 /><rect x=11 y=3 width=6 height=6 rx=1.5 /><rect x=3 y=11 width=6 height=6 rx=1.5 /><path d=\"M14 11.4v5.2M11.4 14h5.2\"/>";
constexpr std::string_view shape_theme
    = "<path d=\"M10 2.5a7.5 7.5 0 1 0 0 15c1.6 0 1.9-1 1.4-2-.6-1.3.2-2.5 1.6-2.5h2c1.5 0 2.5-1.2 2.5-3 0-4.2-3.4-7.5-7.5-7.5z\"/><path d=\"M6.4 10.4v.1M8.2 6.6v.1M12.2 6.6v.1\"/>";
constexpr std::string_view shape_bird
    = "<path d=\"M17.5 6.4l-2.4-.9a3.4 3.4 0 0 0-6.4.8c-.4 2.6-2.7 5-6.2 8.7 6 1.7 12.3-.5 12.7-7z\"/><path d=\"M12.2 5.8v.1M8 14.8v2.4M10.6 14.2v3\"/>";
constexpr std::string_view shape_folder = "<path d=\"M2.5 5.5a1.5 1.5 0 0 1 1.5-1.5h3.6l2 2.2H16a1.5 1.5 0 0 1 1.5 1.5v7A1.5 1.5 0 0 1 16 16.2H4a1.5 1.5 0 0 1-1.5-1.5z\"/>";
constexpr std::string_view shape_drop = "<path d=\"M10 2.8c2.8 3.4 5 5.9 5 8.9a5 5 0 0 1-10 0c0-3 2.2-5.5 5-8.9z\"/>";
constexpr std::string_view shape_none = "<circle cx=10 cy=10 r=7.5 /><path d=\"M4.8 15.2L15.2 4.8\"/>";
constexpr std::string_view shape_check = "<path d=\"M4 10.5l4 4 8-9\" stroke-width=3 />";
constexpr std::string_view shape_up = "<path d=\"M5 12.5l5-5 5 5\"/>";
constexpr std::string_view shape_left = "<path d=\"M12.5 5l-5 5 5 5\"/>";
constexpr std::string_view shape_right = "<path d=\"M7.5 5l5 5-5 5\"/>";
constexpr std::string_view shape_cross = "<path d=\"M5 5l10 10M15 5L5 15\"/>";

struct Section {
    std::string_view name;
    std::string_view title;
    std::string_view shape;
};
constexpr std::array sections {
    Section { "background", "Background", shape_picture },
    Section { "clock", "Clock", shape_clock },
    Section { "style", "Style", shape_letters },
    Section { "widgets", "Widgets", shape_widgets },
};

// The values the page's style sheet reads.
std::string look_of(NewTabPage const& page)
{
    Settings const& set = page.set;
    bool const wallpaper_seen = !page.pictures.empty();
    int const size = set.new_tab_clock_size == "small" ? 64 : set.new_tab_clock_size == "large" ? 136 : set.new_tab_clock_size == "huge" ? 184 : 96;
    // (A face is 220 px across at the size the figures are 96 at.)
    std::string const unit = set.new_tab_clock_size == "small" ? "7" : set.new_tab_clock_size == "large" ? "14" : set.new_tab_clock_size == "huge" ? "18" : "10";
    int const weight = set.new_tab_clock_weight == "light" ? 300 : set.new_tab_clock_weight == "regular" ? 400 : set.new_tab_clock_weight == "medium" ? 500 : 700;
    std::string css = ":root { --ground: " + hex(page.background) + "; --text: " + hex(page.text) + "; --muted: " + hex(page.text_muted)
        + "; --accent: " + hex(page.accent) + "; --font: " + family_css(set.new_tab_font) + "; --clock-font: "
        + family_css(set.new_tab_clock_font.empty() ? set.new_tab_font : set.new_tab_clock_font) + "; --clock-size: " + std::to_string(size)
        + "px; --clock-weight: " + std::to_string(weight) + "; --u: " + unit + "px; --spill: "
        + std::to_string(wallpaper_seen ? -2 * set.new_tab_blur : 0) + "px }\n";
    // (Under a picture that covers the page there is the color alone: a
    // gradient nobody sees would be painted again for every frame of a
    // picture that moves.)
    if (!wallpaper_seen)
        css += "body { background-image: linear-gradient(160deg, " + hex(page.background) + ", " + hex(page.background_end) + ") }\n";
    if (wallpaper_seen && set.new_tab_blur > 0)
        css += ".bg { filter: blur(" + std::to_string(set.new_tab_blur) + "px) }\n";
    if (wallpaper_seen && set.new_tab_dim > 0)
        css += ".scrim { background-color: rgba(0, 0, 0, " + std::string(set.new_tab_dim >= 10 ? "0." : "0.0") + std::to_string(set.new_tab_dim) + ") }\n";
    // Where the words stand: across, down, and the side their lines begin
    // from.
    std::string const& at = set.new_tab_position;
    bool const left = at.ends_with("left");
    bool const right = at.ends_with("right");
    std::string const across = left ? "flex-start" : right ? "flex-end" : "center";
    std::string const down = at.starts_with("top") ? "flex-start" : at.starts_with("bottom") ? "flex-end" : "center";
    css += "#stage { align-items: " + across + "; justify-content: " + down + "; text-align: " + std::string(left ? "left" : right ? "right" : "center")
        + (at == "center" ? "" : "; padding: 56px 64px");
    if (page.over_wallpaper && set.new_tab_shadow)
        css += "; text-shadow: 0 1px 6px rgba(0, 0, 0, 0.6)";
    css += " }\n.zones, .sites { justify-content: " + across + " }\n";
    // On the accent, the words are whichever of black and white reads.
    int const light = (page.accent.r * 299 + page.accent.g * 587 + page.accent.b * 114) / 1000;
    if (!set.new_tab_widgets.empty()) {
        std::string const& look = set.new_tab_widget_look;
        css += ":root { --c-on-accent: " + std::string(light > 140 ? "#101216" : "#ffffff")
            + (look == "light" ? "; --c-ground: rgba(255, 255, 255, 0.86); --c-text: #1b1e25; --c-muted: #5d6470; --c-field: rgba(20, 24, 32, 0.08) }\n"
                    : look == "clear" ? "; --c-ground: transparent; --c-text: " + hex(page.text) + "; --c-muted: " + hex(page.text_muted)
                            + "; --c-field: rgba(127, 127, 127, 0.28) }\n"
                                      : "; --c-ground: rgba(18, 20, 26, 0.72); --c-text: #f2f3f5; --c-muted: #b4bac6; --c-field: rgba(255, 255, 255, 0.1) }\n");
        css += card_sheet;
        // (A column down one side that scrolls when it is longer than the
        // page, or a row along the bottom that goes on in a second one.)
        if (set.new_tab_widgets_at == "bottom")
            css += "#front { flex-direction: column }\n#widgets { flex-wrap: wrap; justify-content: center; align-items: flex-end; max-height: 60%; overflow-y: auto; padding: 0 14px 14px 14px }\n.card { margin: 6px }\n";
        else
            css += "#front { flex-direction: " + std::string(set.new_tab_widgets_at == "right" ? "row" : "row-reverse")
                + " }\n#widgets { flex-direction: column; overflow-y: auto" + (set.new_tab_widgets_at == "right" && !page.customizing ? "; padding-top: 56px" : "")
                + " }\n.card { margin-bottom: 12px }\n";
        if (page.over_wallpaper && set.new_tab_shadow && look == "clear")
            css += "#widgets { text-shadow: 0 1px 6px rgba(0, 0, 0, 0.6) }\n";
    }
    if (page.customizing) {
        // (In a wide window the page makes room for the panel, so that what
        // is being changed can be seen.)
        css += "@media (min-width: 1000px) { #front { right: 392px } }\n";
        css += ":root { --p-ground: " + hex(page.panel_background) + "; --p-text: " + hex(page.panel_text) + "; --p-muted: "
            + hex(page.panel_text_muted) + "; --p-line: " + hex(page.panel_border) + "; --p-field: " + hex(page.panel_field) + "; --p-accent: "
            + hex(page.accent) + "; --p-on-accent: " + (light > 140 ? "#101216" : "#ffffff") + " }\n";
        css += panel_sheet;
    }
    return css;
}

// What is behind the words: a video, or two picture layers — the next one
// fades in over the one showing — and a scrim, so that the words read over
// any picture.
std::string back_of(NewTabPage const& page)
{
    if (page.pictures.empty())
        return {};
    std::string const first = html_escape(page.pictures.front());
    if (page.video)
        return "<video class=bg id=film autoplay muted loop src=\"" + first + "\"></video><div class=scrim></div>";
    std::string html = "<div class=bg id=b0 style=\"background-image: url(&quot;" + first + "&quot;)\"></div><div class=bg id=b1></div>";
    if (page.pictures.size() > 1 && page.rotate_ms > 0) {
        std::string list = "[";
        for (std::size_t i = 0; i < page.pictures.size(); ++i)
            list += (i == 0 ? "" : ",") + json_string(page.pictures[i]);
        html += "<i id=turn hidden data-every=" + std::to_string(page.rotate_ms) + " data-pictures=\"" + html_escape(list + "]") + "\"></i>";
    }
    return html + "<div class=scrim></div>";
}

// The clock, the greeting, the date and the clocks for other places.
std::string stage_of(NewTabPage const& page)
{
    Settings const& set = page.set;
    std::string const figures = figures_of(set.new_tab_clock_12h, page.hour, page.minute, set.new_tab_clock_seconds ? page.second : -1);
    std::string html;
    if (set.new_tab_clock == Settings::NewTabClock::Digital) {
        html += "<div class=\"clock" + std::string(set.new_tab_clock_seconds ? " ticking" : "") + "\" id=clock>" + figures + "</div>";
    } else if (set.new_tab_clock == Settings::NewTabClock::Analog) {
        // A face with a mark for each hour and two hands, or three, each
        // turned about the middle of the face.
        std::string const& kind = set.new_tab_clock_face;
        html += "<div class=\"face " + kind + (set.new_tab_clock_seconds ? " seconds" : "") + "\" id=face role=img aria-label=\"" + figures + "\">";
        if (kind == "numerals") {
            // (Twelve places on a circle of 8.6 units, in hundredths of one
            // from its middle.)
            static constexpr std::array<int, 12> sideways { 0, 430, 745, 860, 745, 430, 0, -430, -745, -860, -745, -430 };
            for (int mark = 0; mark < 12; ++mark) {
                auto const units = [](int hundredths) { return std::string(hundredths < 0 ? "-" : "") + std::to_string(std::abs(hundredths) / 100) + "." + two_digits(std::abs(hundredths) % 100); };
                int const x = sideways[static_cast<std::size_t>(mark)];
                int const y = -sideways[static_cast<std::size_t>((mark + 3) % 12)];
                html += "<div class=numeral style=\"left: calc(50% + " + units(x) + " * var(--u)); top: calc(50% + " + units(y) + " * var(--u))\">"
                    + std::to_string(mark == 0 ? 12 : mark) + "</div>";
            }
        } else if (kind == "classic") {
            for (int mark = 0; mark < 12; ++mark) {
                html += "<div class=\"mark" + std::string(mark % 3 == 0 ? " quarter" : "") + "\" style=\"transform: rotate("
                    + std::to_string(mark * 30) + "deg)\"><i></i></div>";
            }
        }
        // (An hour is thirty degrees, and a minute moves the hour hand half of one.)
        int const hour_tenths = (page.hour % 12) * 300 + page.minute * 5;
        html += "<div class=hand id=hh style=\"transform: rotate(" + std::to_string(hour_tenths / 10) + "." + std::to_string(hour_tenths % 10)
            + "deg)\"></div><div class=hand id=mh style=\"transform: rotate(" + std::to_string(page.minute * 6) + "deg)\"></div>";
        if (set.new_tab_clock_seconds)
            html += "<div class=hand id=sh style=\"transform: rotate(" + std::to_string(page.second * 6) + "deg)\"></div>";
        html += "<div class=pin></div></div>";
    }
    if (set.new_tab_greeting) {
        std::string const name = set.new_tab_name.empty() ? std::string() : ", " + html_escape(set.new_tab_name);
        html += "<div class=greeting><span id=greeting>" + greeting_for(page.hour) + "</span>" + name + "</div>";
    }
    if (std::string const date = new_tab_date(set, page.year, page.month, page.day, page.weekday); !date.empty())
        html += "<div class=date>" + date + "</div>";
    if (!page.zone_clocks.empty()) {
        // The clocks for other places: the time there, what the reader
        // calls the place, and the day where it is not the reader's own.
        html += "<div class=zones>";
        for (NewTabPage::ZoneClock const& clock : page.zone_clocks) {
            html += "<div class=zone><div class=zt data-minutes=\"" + std::to_string(clock.hour * 60 + clock.minute) + "\" data-day=\""
                + std::to_string(clock.day_offset) + "\">" + figures_of(set.new_tab_clock_12h, clock.hour, clock.minute) + "</div><div class=zn>"
                + html_escape(clock.label) + "</div><div class=zd>"
                + std::string(clock.day_offset < 0 ? "Yesterday" : clock.day_offset > 0 ? "Tomorrow" : "") + "</div></div>";
        }
        html += "</div>";
    }
    if (set.new_tab_search) {
        std::string const with = page.search_name.empty() ? std::string("Search or enter an address") : "Search with " + html_escape(page.search_name) + " or enter an address";
        html += "<form class=search><input name=search autocomplete=off placeholder=\"" + with + "\" aria-label=\"" + with + "\"></form>";
    }
    if (!page.sites.empty()) {
        html += "<div class=sites>";
        for (NewTabPage::Site const& site : page.sites) {
            // Its icon, or the first letter of its host on a color that is
            // always that host's.
            std::string const icon = site.icon.empty() ? std::string() : html_escape(site.icon);
            static constexpr std::array<std::string_view, 8> grounds { "#3f6fb5", "#8a4f9e", "#2f8577", "#b5563f", "#a07a2c", "#4c7d3a", "#a8446b", "#566173" };
            std::size_t sum = 0;
            for (unsigned char const c : site.host)
                sum = sum * 31 + c;
            char const first = site.host.empty() ? '?' : site.host.front();
            std::string const letter(1, first >= 'a' && first <= 'z' ? static_cast<char>(first - 'a' + 'A') : first);
            std::string const called = html_escape(site.title.empty() ? site.host : site.title);
            html += "<div class=site><a href=\"" + html_escape(site.url) + "\" title=\"" + called + "\"><span class=tile style=\""
                + (icon.empty() ? "background-color: " + std::string(grounds[sum % grounds.size()]) + "\">" + html_escape(letter)
                                : "background-color: rgba(255, 255, 255, 0.9); background-image: url(&quot;" + icon + "&quot;)\">")
                + "</span><span class=called>" + called + "</span></a>"
                + (set.new_tab_shortcuts == "visited" ? "<button data-ask=\"site-hide=" + html_escape(encode_query_value(site.host))
                              + "\" title=\"Do not show this site\" aria-label=\"Do not show " + html_escape(site.host) + "\">\xC3\x97</button>" : "")
                + "</div>";
        }
        html += "</div>";
    }
    return html;
}

// --- The widgets -------------------------------------------------------------

std::string todo_card(NewTabPage const& page)
{
    NewTabContent const& kept = page.content;
    NewTabContent::List const& list = kept.lists[std::min(kept.list_shown, kept.lists.size() - 1)];
    std::string html = "<section class=card id=todo aria-label=\"To-do list\"><div class=top>";
    if (kept.lists.size() > 1) {
        html += "<select name=list-show data-send=list-show aria-label=\"Which list\">";
        for (std::size_t i = 0; i < kept.lists.size(); ++i)
            html += "<option value=" + std::to_string(i + 1) + (i == kept.list_shown ? " selected" : "") + ">" + html_escape(kept.lists[i].name) + "</option>";
        html += "</select>";
    } else {
        html += "<h4>" + html_escape(list.name) + "</h4>";
    }
    html += "</div><form><input name=todo-add maxlength=500 autocomplete=off placeholder=\"Add an item\" aria-label=\"Add an item\"></form>";
    std::size_t done = 0;
    if (!list.items.empty()) {
        html += "<div class=items>";
        for (NewTabContent::Item const& item : list.items) {
            std::string const id = std::to_string(item.id);
            done += item.done ? 1 : 0;
            html += "<div class=\"item" + std::string(item.done ? " done" : "") + "\" data-id=" + id + "><button class=box role=checkbox aria-checked="
                + (item.done ? "true" : "false") + " data-ask=\"todo-done=" + id + "\" aria-label=\"" + html_escape(item.text) + "\">"
                + drawing(shape_check, 13) + "</button><span class=words title=\"Double-click to change\">" + html_escape(item.text)
                + "</span><button class=away data-ask=\"todo-remove=" + id + "\" aria-label=\"Remove " + html_escape(item.text) + "\">\xC3\x97</button></div>";
        }
        std::size_t const left = list.items.size() - done;
        html += "</div><div class=low><span>" + (left == 0 ? std::string("All done") : std::to_string(left) + " left") + "</span><span>"
            + (done > 0 ? "<button data-ask=\"todo-clear=done\">Clear done</button>" : "") + "<button id=copy>Copy</button></span></div>";
    }
    return html + "</section>";
}

std::string notes_card(NewTabPage const& page)
{
    // (A new line first: the one an HTML reader drops after the tag.)
    return "<section class=card id=notes aria-label=Notes><div class=top><h4>Notes</h4></div><textarea name=notes placeholder=\"Write something\xE2\x80\xA6\" "
           "aria-label=Notes>\n"
        + html_escape(page.content.notes) + "</textarea></section>";
}

std::string timer_figures(int seconds) { return two_digits(seconds / 60) + ":" + two_digits(seconds % 60); }

std::string timer_card(NewTabPage const& page)
{
    NewTabContent const& kept = page.content;
    int const left = kept.timer_left(page.moment);
    bool const begun = kept.running || left != kept.timer_whole();
    // (The ring is 366 long, and as much of it is drawn as there is time left.)
    return "<section class=card id=timer aria-label=\"Focus timer\"><div class=top><h4>" + std::string(kept.on_break ? "Break" : "Focus")
        + "</h4><button data-ask=\"timer=skip\">" + (kept.on_break ? "Back to focus" : "Take a break")
        + "</button></div><div class=ring><svg width=132 height=132 viewBox=\"0 0 132 132\" fill=none stroke-width=7 aria-hidden=true>"
          "<circle cx=66 cy=66 r=58.25 stroke=\"var(--c-field)\"/><circle id=arc cx=66 cy=66 r=58.25 stroke=\"var(--accent)\" stroke-linecap=round "
          "transform=\"rotate(-90 66 66)\" stroke-dasharray=\"" + std::to_string(366 * left / kept.timer_whole()) + " 366\"/></svg><div class=figure id=left>"
        + timer_figures(left) + "</div></div><div class=keys>"
        + (kept.running ? "<button class=strong data-ask=\"timer=pause\">Pause</button>"
                        : "<button class=strong data-ask=\"timer=start\">" + std::string(begun ? "Resume" : "Start") + "</button>")
        + (begun ? "<button data-ask=\"timer=reset\">Reset</button>" : "") + "</div></section>";
}

std::string calendar_card(NewTabPage const& page)
{
    static constexpr std::array<std::string_view, 12> month_names { "January", "February", "March", "April", "May", "June", "July", "August", "September",
        "October", "November", "December" };
    static constexpr std::array<std::string_view, 7> names { "S", "M", "T", "W", "T", "F", "S" };
    using namespace std::chrono;
    year_month const shown = year_month { std::chrono::year(page.year), std::chrono::month(static_cast<unsigned>(page.month)) } + std::chrono::months(page.month_shown);
    unsigned const begins = page.set.new_tab_week_start == "monday" ? 1 : 0;
    std::string html = "<section class=card id=calendar aria-label=Calendar><div class=top><h4>" + std::string(month_names[static_cast<unsigned>(shown.month()) - 1])
        + " " + std::to_string(static_cast<int>(shown.year())) + "</h4>"
        + (page.month_shown == 0 ? "" : "<button data-ask=\"month=0\">Today</button>") + "<button data-ask=\"month=" + std::to_string(page.month_shown - 1)
        + "\" aria-label=\"The month before\">" + drawing(shape_left, 16) + "</button><button data-ask=\"month=" + std::to_string(page.month_shown + 1)
        + "\" aria-label=\"The month after\">" + drawing(shape_right, 16) + "</button></div><div class=days>";
    for (unsigned i = 0; i < 7; ++i)
        html += "<span class=name>" + std::string(names[(i + begins) % 7]) + "</span>";
    sys_days const first = sys_days(shown / 1);
    unsigned const before = (weekday(first).c_encoding() + 7 - begins) % 7;
    unsigned const length = static_cast<unsigned>((shown / last).day());
    unsigned const cells = (before + length + 6) / 7 * 7;
    for (unsigned i = 0; i < cells; ++i) {
        year_month_day const date(first + days(static_cast<int>(i) - static_cast<int>(before)));
        std::string const number = std::to_string(static_cast<unsigned>(date.day()));
        bool const today = static_cast<int>(date.year()) == page.year && static_cast<unsigned>(date.month()) == static_cast<unsigned>(page.month)
            && static_cast<unsigned>(date.day()) == static_cast<unsigned>(page.day);
        html += date.month() != shown.month() ? "<span class=out>" + number + "</span>"
            : today ? "<span aria-current=date><b>" + number + "</b></span>" : "<span>" + number + "</span>";
    }
    return html + "</div></section>";
}

std::string countdown_card(NewTabPage const& page)
{
    NewTabContent const& kept = page.content;
    std::string const name = html_escape(kept.countdown_name);
    std::string html = "<section class=card id=countdown aria-label=Countdown>";
    std::optional<int> const days = days_until(kept.countdown_date, page.year, page.month, page.day);
    if (!days)
        return html + "<div class=top><h4>Countdown</h4></div><form><input name=countdown-date autocomplete=off placeholder=\"Date, such as 2027-06-30\" "
                      "aria-label=\"The date to count down to\"></form></section>";
    int const many = std::abs(*days);
    if (many == 0)
        return html + "<div class=count>Today</div><div>" + (name.empty() ? std::string("The day is here.") : name) + "</div></section>";
    return html + "<div class=count>" + std::to_string(many) + "</div><div>" + (many == 1 ? "day " : "days ") + (*days > 0 ? "until " : "since ")
        + (name.empty() ? html_escape(kept.countdown_date) : name) + "</div></section>";
}

std::string weather_picture(NewTabPage const& page, WeatherCondition const& condition)
{
    if (page.weather_pictures.empty())
        return {};
    return "<img src=\"" + html_escape(page.weather_pictures + std::string(condition.picture)) + ".png\" alt=\"" + std::string(condition.words) + "\">";
}

std::string weather_card(NewTabPage const& page)
{
    WeatherReport const& weather = page.weather;
    std::string html = "<section class=\"card weather\" id=weather aria-label=Weather><div class=top><h4>"
        + (weather.place ? html_escape(weather.place->name) : std::string("Weather")) + "</h4></div>";
    std::string const note = weather.note.empty() ? std::string() : "<p role=status>" + html_escape(weather.note) + "</p>";
    if (!weather.place) {
        html += "<form><input name=weather-search maxlength=100 autocomplete=off placeholder=\"City or postal code\" aria-label=\"City or postal code\"></form>";
        if (weather.waiting)
            html += "<p role=status>Looking for it\xE2\x80\xA6</p>";
        if (!weather.found.empty()) {
            html += "<div class=found>";
            for (std::size_t i = 0; i < weather.found.size(); ++i)
                html += "<button data-ask=\"weather-place=" + std::to_string(i + 1) + "\">" + html_escape(weather.found[i].name) + "<small>"
                    + html_escape(weather.found[i].region) + "</small></button>";
            html += "</div>";
        }
        return html + note + "</section>";
    }
    if (!weather.forecast)
        return html + (note.empty() ? std::string("<p role=status>Getting the forecast\xE2\x80\xA6</p>") : note) + "</section>";
    Forecast const& forecast = *weather.forecast;
    WeatherCondition const now = weather_condition(forecast.code, forecast.is_day, forecast.wind);
    html += "<div class=now>" + weather_picture(page, now) + "<div><b>" + degrees_text(forecast.temperature, page.fahrenheit) + "</b>" + std::string(now.words)
        + "<br>Feels like " + degrees_text(forecast.feels_like, page.fahrenheit) + "</div></div><div class=ahead>";
    static constexpr std::array<std::string_view, 7> names { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
    for (Forecast::Day const& day : forecast.days) {
        if (&day - forecast.days.data() >= 5)
            break;
        WeatherCondition const then = weather_condition(day.code, true);
        html += "<div title=\"" + std::string(then.words) + "\">" + std::string(names[static_cast<std::size_t>(day.weekday) % 7]) + weather_picture(page, then)
            + degrees_text(day.high, page.fahrenheit) + "<br><i>" + degrees_text(day.low, page.fahrenheit) + "</i></div>";
    }
    return html + "</div>" + note + "<div class=low><span>" + (page.fahrenheit ? "\xC2\xB0" "F" : "\xC2\xB0" "C") + "</span><a href=\""
        + std::string(weather_source_address) + "\">Weather data by Open-Meteo.com</a></div></section>";
}

std::string widgets_of(NewTabPage const& page)
{
    std::string html;
    for (std::string const& widget : new_tab_widgets_of(page.set.new_tab_widgets)) {
        html += widget == "todo" ? todo_card(page) : widget == "notes" ? notes_card(page) : widget == "timer" ? timer_card(page)
            : widget == "calendar" ? calendar_card(page) : widget == "weather" ? weather_card(page) : countdown_card(page);
    }
    return html;
}

// --- The panel -------------------------------------------------------------

// The address a choice in the panel is.
std::string change(std::string_view key, std::string_view value)
{
    return "about:newtab?customize=1&amp;set=" + std::string(key) + "&amp;to=" + html_escape(encode_query_value(value));
}

std::string option(std::string_view key, std::string_view value, std::string_view label, bool chosen)
{
    if (chosen)
        return "<b aria-current=true>" + std::string(label) + "</b>";
    return "<a href=\"" + change(key, value) + "\">" + std::string(label) + "</a>";
}

// A row that is a switch: a click anywhere on it turns it.
std::string toggle(std::string_view key, std::string_view label, bool on, std::string_view hint = {})
{
    return "<a class=\"row" + std::string(on ? " on" : "") + "\" role=switch aria-checked=" + (on ? "true" : "false") + " href=\""
        + change(key, on ? "off" : "on") + "\"><span>" + std::string(label) + (hint.empty() ? std::string() : "<small>" + std::string(hint) + "</small>")
        + "</span><span class=switch><i></i></span></a>";
}

using Offered = std::pair<std::string_view, std::string_view>; // a value, and what it is called

std::string segments(std::string_view key, std::vector<Offered> const& offered, std::string_view now, bool wide = false)
{
    std::string html = "<div class=\"seg" + std::string(wide ? " wide" : "") + "\">";
    for (auto const& [value, label] : offered)
        html += option(key, value, label, value == now);
    return html + "</div>";
}

std::string row(std::string_view label, std::string_view control)
{
    return "<div class=row><span>" + std::string(label) + "</span>" + std::string(control) + "</div>";
}

std::string slider(std::string_view key, std::string_view label, int now, int most, std::string_view unit)
{
    return row(label, "<span class=slide><input type=range min=0 max=" + std::to_string(most) + " value=" + std::to_string(now) + " data-set="
            + std::string(key) + " data-unit=\"" + std::string(unit) + "\" aria-label=\"" + std::string(label) + "\"><output>" + std::to_string(now)
            + std::string(unit) + "</output></span>");
}

// A color written out, beside a spot of it.
std::string color_field(std::string_view attributes, std::string_view color, std::string_view label)
{
    return "<input class=\"text hex\" maxlength=7 spellcheck=false " + std::string(attributes) + " value=\"" + std::string(color) + "\" title=\""
        + std::string(label) + "\" aria-label=\"" + std::string(label) + "\" style=\"border-left-color: " + std::string(color) + "\">";
}

// A row of colors to take one from, one that is as the page has it by
// itself, and one of the reader's own mixing.
std::string colors(std::string_view key, std::string_view now, std::string_view mixed)
{
    std::string html = "<div class=dots><a class=\"auto" + std::string(now == "auto" ? " on" : "") + "\" href=\"" + change(key, "auto") + "\">Auto</a>";
    bool offered = now == "auto";
    for (std::string_view const color : { "#ffffff", "#f6c177", "#f28fad", "#8bd5ca", "#7cb7ff", "#16181e" }) {
        offered = offered || color == now;
        html += "<a" + std::string(color == now ? " class=on" : "") + " href=\"" + change(key, color) + "\" style=\"background-color: "
            + std::string(color) + "\" aria-label=\"" + std::string(color) + "\"></a>";
    }
    return html + color_field("data-set=" + std::string(key), offered ? mixed : now, "Another color") + "</div>";
}

// The font a part of the page is set in: three that every computer has, and
// every family that is installed.
std::string fonts(NewTabPage const& page, std::string_view key, std::string_view now, std::string_view sample, std::string_view as_it_comes)
{
    std::string html = "<div class=faces>";
    for (auto const& [value, label] : { Offered { "", as_it_comes }, Offered { "serif", "Serif" }, Offered { "monospace", "Fixed width" } }) {
        std::string const face = value.empty() ? family_css(key == "new-tab-clock-font" ? page.set.new_tab_font : std::string()) : std::string(value);
        html += "<a" + std::string(value == now ? " class=on" : "") + " href=\"" + change(key, value) + "\"><b style=\"font-family: " + html_escape(face)
            + "\">" + std::string(sample) + "</b>" + std::string(label) + "</a>";
    }
    html += "</div><select data-set=" + std::string(key) + " aria-label=\"Installed fonts\">";
    bool const from_list = !now.empty() && now != "serif" && now != "monospace";
    bool listed = false;
    std::string options;
    for (std::string const& family : page.font_families) {
        bool const chosen = family == now;
        listed = listed || chosen;
        options += "<option" + std::string(chosen ? " selected" : "") + ">" + html_escape(family) + "</option>";
    }
    if (from_list && !listed)
        options = "<option selected>" + html_escape(now) + "</option>" + options;
    if (!from_list)
        html += "<option value=\"" + html_escape(now) + "\" selected>Another installed font\xE2\x80\xA6</option>";
    return html + options + "</select>";
}

std::string background_section(NewTabPage const& page)
{
    using Wallpaper = Settings::NewTabWallpaper;
    Settings const& set = page.set;
    std::string html = "<h3>Wallpaper</h3><div class=kinds>";
    auto const kind = [&html, &set](Wallpaper wallpaper, std::string_view value, std::string_view label, std::string_view shape) {
        html += "<a" + std::string(set.new_tab_wallpaper == wallpaper ? " class=on aria-current=true" : "") + " href=\"" + change("new-tab-wallpaper", value)
            + "\">" + drawing(shape, 22) + std::string(label) + "</a>";
    };
    kind(Wallpaper::Default, "default", "Default", shape_theme);
    kind(Wallpaper::Sashfold, "sashfold", "Sashfold\xE2\x80\x99s", shape_bird);
    kind(Wallpaper::Picture, "picture", "My picture", shape_picture);
    kind(Wallpaper::Folder, "folder", "My folder", shape_folder);
    kind(Wallpaper::Color, "color", "Color", shape_drop);
    kind(Wallpaper::None, "none", "None", shape_none);
    html += "</div>";
    if (!page.wallpaper_note.empty())
        html += "<p class=note>" + html_escape(page.wallpaper_note) + "</p>";
    bool at_random = false;
    if (set.new_tab_wallpaper == Wallpaper::Sashfold) {
        if (page.sashfold_wallpapers.empty()) {
            html += "<p class=hint>Sashfold\xE2\x80\x99s wallpapers are not installed here.</p>";
        } else {
            std::string const& chosen = set.new_tab_wallpaper_sashfold;
            bool const shuffled = shuffles_wallpapers(chosen);
            at_random = shuffled;
            // (Off keeps the one this tab shows.)
            std::string showing = page.sashfold_wallpapers.front().name;
            for (NewTabPage::Own const& own : page.sashfold_wallpapers) {
                if (!page.pictures.empty() && own.url == page.pictures.front())
                    showing = own.name;
            }
            html += "<a class=\"row under" + std::string(shuffled ? " on" : "") + "\" role=switch aria-checked=" + (shuffled ? "true" : "false")
                + " href=\"" + change("new-tab-wallpaper-sashfold", shuffled ? std::string_view(showing) : std::string_view("shuffle"))
                + "\"><span>Shuffle</span><span class=switch><i></i></span></a>";
            // The pictures by the sets they come in, those in none last, and
            // where there is more than one set the choice of what to shuffle.
            struct Group {
                std::string_view label;
                std::string_view one;
                std::vector<NewTabPage::Own const*> members;
            };
            std::vector<Group> groups;
            std::vector<Offered> offered { { "shuffle", "All" } };
            std::vector<std::string> keys;
            keys.reserve(wallpaper_sets().size());
            for (WallpaperSet const& one : wallpaper_sets()) {
                Group group { one.label, one.one, {} };
                for (NewTabPage::Own const& own : page.sashfold_wallpapers) {
                    if (wallpaper_set_of(own.name) == one.key)
                        group.members.push_back(&own);
                }
                if (group.members.empty())
                    continue;
                groups.push_back(std::move(group));
                keys.push_back("shuffle-" + std::string(one.key));
                offered.push_back({ keys.back(), one.label });
            }
            Group rest { "More", "Wallpaper", {} };
            for (NewTabPage::Own const& own : page.sashfold_wallpapers) {
                if (wallpaper_set_of(own.name).empty())
                    rest.members.push_back(&own);
            }
            if (!rest.members.empty())
                groups.push_back(std::move(rest));
            if (shuffled && offered.size() > 2)
                html += row("Pick from", segments("new-tab-wallpaper-sashfold", offered, chosen));
            for (Group const& group : groups) {
                if (groups.size() > 1)
                    html += "<h4>" + std::string(group.label) + "</h4>";
                html += "<div class=thumbs>";
                int number = 0;
                for (NewTabPage::Own const* const own : group.members) {
                    std::string const label = std::string(group.one) + " " + std::to_string(++number);
                    html += "<a" + std::string(own->name == chosen ? " class=on" : "") + " href=\"" + change("new-tab-wallpaper-sashfold", own->name)
                        + "\" style=\"background-image: url(&quot;" + html_escape(own->url) + "&quot;)\" aria-label=\"" + label + "\" title=\"" + label
                        + "\"></a>";
                }
                html += "</div>";
            }
        }
    } else if (set.new_tab_wallpaper == Wallpaper::Picture) {
        if (!set.new_tab_wallpaper_picture.empty())
            html += "<p class=path>" + html_escape(set.new_tab_wallpaper_picture) + "</p>";
        html += "<a class=\"button under\" href=\"about:newtab?customize=1&amp;choose=picture\">Choose a picture or video\xE2\x80\xA6</a>";
        html += "<p class=hint>Animated pictures play, and so do MP4 and WebM videos, without their sound.</p>";
    } else if (set.new_tab_wallpaper == Wallpaper::Folder) {
        at_random = true;
        if (!set.new_tab_wallpaper_folder.empty())
            html += "<p class=path>" + html_escape(set.new_tab_wallpaper_folder) + "</p>";
        html += "<a class=\"button under\" href=\"about:newtab?customize=1&amp;choose=folder\">Choose a folder\xE2\x80\xA6</a>";
        html += "<p class=hint>One of its pictures or videos is shown, picked at random.</p>";
    } else if (set.new_tab_wallpaper == Wallpaper::Color) {
        html += "<div class=dots>";
        static constexpr std::array<std::string_view, 14> offered { "#1d3557,#457b9d", "#0f2027,#2c5364", "#134e4a,#5eada0", "#3a1c71,#d76d77",
            "#42275a,#734b6d", "#7f2f2f,#e0915a", "#232526,#5a6066", "#f6d8c6,#c9d6ee", "#1e293b", "#14342b", "#3b1f2b", "#5b4636", "#0b0c10", "#eceff4" };
        for (std::string_view const color : offered) {
            std::size_t const comma = color.find(',');
            std::string const first(color.substr(0, comma));
            std::string const second(comma == std::string_view::npos ? color : color.substr(comma + 1));
            html += "<a" + std::string(color == set.new_tab_wallpaper_color ? " class=on" : "") + " href=\"" + change("new-tab-wallpaper-color", color)
                + "\" style=\"background-image: linear-gradient(160deg, " + first + ", " + second + ")\" aria-label=\"" + std::string(color) + "\"></a>";
        }
        std::string const& now = set.new_tab_wallpaper_color;
        std::string const first = now.substr(0, 7);
        std::string const second = now.size() > 8 ? now.substr(8) : first;
        html += "</div>" + row("Your own", "<span class=pair data-pair=new-tab-wallpaper-color>" + color_field("", first, "The color at the top")
                + color_field("", second, "The color at the bottom") + "</span>");
    } else if (set.new_tab_wallpaper == Wallpaper::Default) {
        html += "<p class=hint>Your theme\xE2\x80\x99s pictures when it has some, and one of Sashfold\xE2\x80\x99s when it has none.</p>";
        at_random = page.over_wallpaper;
    }
    if (at_random) {
        html += row("Show another", segments("new-tab-shuffle-every", { { "tab", "Every tab" }, { "hour", "Hourly" }, { "day", "Daily" } },
                set.new_tab_shuffle_every));
    }
    if (!page.pictures.empty()) {
        html += "<h3>Adjust</h3>" + slider("new-tab-dim", "Darken", set.new_tab_dim, 90, "%") + slider("new-tab-blur", "Blur", set.new_tab_blur, 40, " px");
    }
    return html;
}

std::string clock_section(NewTabPage const& page)
{
    Settings const& set = page.set;
    bool const digital = set.new_tab_clock == Settings::NewTabClock::Digital;
    bool const analog = set.new_tab_clock == Settings::NewTabClock::Analog;
    std::string html = "<h3>Clock</h3>"
        + segments("new-tab-clock", { { "digital", "Digital" }, { "analog", "Analog" }, { "none", "None" } }, digital ? "digital" : analog ? "analog" : "none", true);
    if (analog) {
        html += "<div class=under></div>"
            + row("Face", segments("new-tab-clock-face", { { "classic", "Marks" }, { "numerals", "Numbers" }, { "minimal", "Plain" } }, set.new_tab_clock_face));
    }
    if (digital || analog) {
        html += row("Size", segments("new-tab-clock-size", { { "small", "S" }, { "medium", "M" }, { "large", "L" }, { "huge", "XL" } }, set.new_tab_clock_size));
        html += toggle("new-tab-clock-seconds", "Seconds", set.new_tab_clock_seconds);
    }
    if (!analog && (digital || !page.zone_clocks.empty()))
        html += toggle("new-tab-clock-12h", "12-hour time", set.new_tab_clock_12h);
    if (digital || (analog && set.new_tab_clock_face == "numerals")) {
        html += "<h3>Clock font</h3>" + fonts(page, "new-tab-clock-font", set.new_tab_clock_font, "12:34", "Same as text");
        html += "<div class=under></div>"
            + row("Weight", segments("new-tab-clock-weight", { { "light", "Light" }, { "regular", "Regular" }, { "medium", "Medium" }, { "bold", "Bold" } },
                  set.new_tab_clock_weight));
    }
    html += "<h3>Greeting</h3>" + toggle("new-tab-greeting", "Greet me", set.new_tab_greeting);
    if (set.new_tab_greeting) {
        html += row("Name", "<input class=text data-set=new-tab-name maxlength=40 placeholder=\"Optional\" aria-label=\"Your name\" value=\""
                + html_escape(set.new_tab_name) + "\">");
    }
    html += "<h3>Date</h3>" + toggle("new-tab-day", "Day of the week", set.new_tab_day) + toggle("new-tab-date", "Month and day", set.new_tab_date)
        + toggle("new-tab-year", "Year", set.new_tab_year);
    if (set.new_tab_date) {
        std::string choices = "<select data-set=new-tab-date-format aria-label=\"How the date is written\">";
        for (std::string_view const format : { "month-first", "day-first", "numbers-month-first", "numbers-day-first", "iso" }) {
            // (Each as today's date looks in it.)
            Settings as = set;
            as.new_tab_date_format = std::string(format);
            choices += "<option value=" + std::string(format) + (format == set.new_tab_date_format ? " selected" : "") + ">"
                + new_tab_date(as, page.year, page.month, page.day, page.weekday) + "</option>";
        }
        html += row("Written as", choices + "</select>");
    }
    return html;
}

std::string style_section(NewTabPage const& page)
{
    Settings const& set = page.set;
    std::string html = "<h3>Text font</h3>" + fonts(page, "new-tab-font", set.new_tab_font, "Aa", "Standard");
    html += "<h3>Text color</h3>" + colors("new-tab-text-color", set.new_tab_text_color, hex(page.text));
    html += "<h3>Accent color</h3>" + colors("new-tab-accent", set.new_tab_accent, hex(page.accent));
    html += "<h3>Position</h3>";
    std::string place = "<div class=place>";
    for (auto const& [value, label] : { Offered { "top-left", "Top left" }, Offered { "top", "Top" }, Offered { "top-right", "Top right" },
             Offered { "left", "Left" }, Offered { "center", "Center" }, Offered { "right", "Right" }, Offered { "bottom-left", "Bottom left" },
             Offered { "bottom", "Bottom" }, Offered { "bottom-right", "Bottom right" } }) {
        place += "<a" + std::string(value == set.new_tab_position ? " class=on aria-current=true" : "") + " href=\"" + change("new-tab-position", value)
            + "\" title=\"" + std::string(label) + "\" aria-label=\"" + std::string(label) + "\"><i></i></a>";
    }
    html += row("Clock and text", place + "</div>");
    if (page.over_wallpaper)
        html += toggle("new-tab-shadow", "Text shadow", set.new_tab_shadow);
    return html;
}

std::string widgets_section(NewTabPage const& page)
{
    Settings const& set = page.set;
    NewTabContent const& kept = page.content;
    std::vector<std::string> const chosen = new_tab_widgets_of(set.new_tab_widgets);
    struct Widget {
        std::string_view name;
        std::string_view title;
        std::string_view hint;
    };
    static constexpr std::array<Widget, 6> offered { { { "todo", "To-do list", "Up to ten lists" }, { "notes", "Notes", "Kept on this computer" },
        { "timer", "Focus timer", "Work, then a break" }, { "calendar", "Calendar", "The month at a glance" },
        { "countdown", "Countdown", "Days until a date" }, { "weather", "Weather", "Now and the days ahead" } } };
    // Those the page shows, in their order, each with the way up; then the
    // others.
    std::string html = "<h3>Widgets</h3>";
    auto const line = [&html](Widget const& widget, bool on, bool up) {
        html += "<div class=\"row widget\"><a class=\"row" + std::string(on ? " on" : "") + "\" role=switch aria-checked=" + (on ? "true" : "false")
            + " href=\"about:newtab?customize=1&amp;widget-" + (on ? "off" : "on") + "=" + std::string(widget.name) + "\"><span>" + std::string(widget.title)
            + "<small>" + std::string(widget.hint) + "</small></span><span class=switch><i></i></span></a>"
            + (up ? "<a class=up href=\"about:newtab?customize=1&amp;widget-up=" + std::string(widget.name) + "\" title=\"Move up\" aria-label=\"Move "
                          + std::string(widget.title) + " up\">" + drawing(shape_up, 16) + "</a>" : "<span class=up></span>")
            + "</div>";
    };
    for (std::string const& name : chosen)
        line(*std::ranges::find(offered, name, &Widget::name), true, name != chosen.front());
    for (Widget const& widget : offered) {
        if (std::ranges::find(chosen, widget.name) == chosen.end())
            line(widget, false, false);
    }
    if (!chosen.empty()) {
        html += "<div class=under></div>"
            + row("Place", segments("new-tab-widgets-at", { { "left", "Left" }, { "bottom", "Bottom" }, { "right", "Right" } }, set.new_tab_widgets_at))
            + row("Look", segments("new-tab-widget-look", { { "dark", "Dark" }, { "light", "Light" }, { "clear", "Clear" } }, set.new_tab_widget_look));
    }
    auto const shown = [&chosen](std::string_view name) { return std::ranges::find(chosen, name) != chosen.end(); };
    if (shown("todo")) {
        html += "<h3>Lists</h3>";
        for (std::size_t i = 0; i < kept.lists.size(); ++i) {
            std::string const number = std::to_string(i + 1);
            html += "<div class=row><input class=text data-send=list-name data-number=" + number + " maxlength=60 aria-label=\"The name of list " + number
                + "\" value=\"" + html_escape(kept.lists[i].name) + "\"><a class=plain href=\"about:newtab?customize=1&amp;list-remove=" + number
                + "\" data-sure=\"" + (kept.lists[i].items.empty() ? "" : "Really?") + "\">Remove</a></div>";
        }
        if (kept.lists.size() < NewTabStore::most_lists)
            html += "<form><input type=hidden name=customize value=1><input class=text name=list-add maxlength=60 placeholder=\"A new list\" "
                    "aria-label=\"The name of a new list\"><button>Add</button></form>";
    }
    if (shown("timer")) {
        auto const minutes = [](std::string_view name, std::string_view label, int now) {
            return row(label, "<span class=minutes><input class=text data-send=" + std::string(name) + " inputmode=numeric maxlength=3 value="
                    + std::to_string(now) + " aria-label=\"" + std::string(label) + ", in minutes\"> min</span>");
        };
        html += "<h3>Focus timer</h3>" + minutes("timer-focus", "Focus", kept.focus_minutes) + minutes("timer-break", "Break", kept.break_minutes);
    }
    if (shown("calendar"))
        html += "<h3>Calendar</h3>" + row("Weeks begin on", segments("new-tab-week-start", { { "sunday", "Sunday" }, { "monday", "Monday" } }, set.new_tab_week_start));
    if (shown("countdown")) {
        html += "<h3>Countdown</h3>"
            + row("Date", "<input class=text data-send=countdown-date maxlength=10 placeholder=2027-06-30 aria-label=\"The date to count down to\" value=\""
                    + html_escape(kept.countdown_date) + "\">")
            + row("Name", "<input class=text data-send=countdown-name maxlength=80 placeholder=Vacation aria-label=\"What the day is\" value=\""
                    + html_escape(kept.countdown_name) + "\">");
    }
    if (shown("weather")) {
        html += "<h3>Weather</h3>";
        if (page.weather.place)
            html += "<div class=row><span>" + html_escape(page.weather.place->name) + "<small>" + html_escape(page.weather.place->region)
                + "</small></span><a class=plain href=\"about:newtab?customize=1&amp;weather-forget=1\">Change</a></div>";
        html += row("Degrees", segments("new-tab-weather-unit", { { "auto", "Auto" }, { "celsius", "Celsius" }, { "fahrenheit", "Fahrenheit" } }, set.new_tab_weather_unit))
            + "<p class=hint>The forecasts come from Open-Meteo.com. Sashfold sends it what you search for and the rough location of the place you choose, "
              "and nothing else about you.</p>";
    }
    html += "<h3>Search</h3>" + toggle("new-tab-search", "Search box", set.new_tab_search) + "<h3>Shortcuts</h3>"
        + segments("new-tab-shortcuts", { { "none", "None" }, { "visited", "Most visited" }, { "bookmarks", "Bookmarks" } }, set.new_tab_shortcuts, true);
    if (set.new_tab_shortcuts == "bookmarks")
        html += "<p class=hint>The first eight of your bookmarks bar.</p>";
    else if (set.new_tab_shortcuts == "visited" && !kept.hidden_sites.empty())
        html += "<div class=row><span>Sites you took away<small>" + std::to_string(kept.hidden_sites.size())
            + "</small></span><a class=plain href=\"about:newtab?customize=1&amp;sites-show=all\">Show again</a></div>";
    // The clocks for other places: each with the way to take it away, and a
    // form that adds one by a city's or a zone's name.
    html += "<h3>World clocks</h3>";
    for (std::size_t index = 0; index < page.zone_clocks.size(); ++index) {
        NewTabPage::ZoneClock const& clock = page.zone_clocks[index];
        html += "<div class=row><span>" + html_escape(clock.label) + "<small>" + html_escape(clock.zone) + "</small></span>"
            "<a class=plain href=\"about:newtab?customize=1&amp;clock-remove=" + std::to_string(index + 1) + "\" aria-label=\"Remove the clock for "
            + html_escape(clock.label) + "\">Remove</a></div>";
    }
    if (page.zone_clocks_full) {
        html += "<p class=hint>Four clocks at most. Remove one to add another.</p>";
    } else {
        html += "<form action=\"about:newtab\"><input type=hidden name=customize value=1>"
                "<input class=text name=clock-add aria-label=\"A city or a time zone\" placeholder=\"City or time zone\">"
                "<input class=text name=clock-name aria-label=\"What to call it (optional)\" placeholder=\"Name (optional)\">"
                "<button>Add</button></form>";
    }
    return html;
}

// The cog, and the panel in its place where it is open.
std::string side_of(NewTabPage const& page)
{
    if (!page.customizing) {
        return "<a class=cog href=\"about:newtab?customize=1\" aria-label=\"Customize this page\" title=\"Customize this page\">"
               // (A ring with eight teeth: the teeth are short thick strokes
               // outward from the ring, four upright and four on the slant.)
               "<svg width=\"28\" height=\"28\" viewBox=\"0 0 28 28\" fill=\"none\" stroke=\"currentColor\">"
               "<circle cx=\"14\" cy=\"14\" r=\"6\" stroke-width=\"3.2\"/>"
               "<path stroke-width=\"4.2\" d=\"M14 2.6v4M14 21.4v4M2.6 14h4M21.4 14h4M5.94 5.94l2.83 2.83M19.23 19.23l2.83 2.83M5.94 22.06l2.83-2.83M19.23 8.77l2.83-2.83\"/>"
               "</svg></a>";
    }
    std::string_view const shown = std::ranges::find(sections, page.section, &Section::name) != sections.end() ? std::string_view(page.section)
                                                                                                             : sections.front().name;
    std::string html = "<div class=panel role=dialog aria-label=\"Customize this page\"><div class=head><h2>Customize this page</h2>"
                       "<a class=shut href=\"about:newtab\" aria-label=\"Close\" title=\"Close\">"
        + drawing(shape_cross) + "</a></div><div class=tabs>";
    for (Section const& section : sections) {
        bool const here = section.name == shown;
        html += "<a" + std::string(here ? " class=on aria-current=true" : "") + " href=\"about:newtab?customize=1&amp;section=" + std::string(section.name)
            + "\">" + drawing(section.shape) + std::string(section.title) + "</a>";
    }
    html += "</div><div class=rows id=rows data-at=" + std::to_string(std::max(0, page.panel_scroll)) + ">";
    if (!page.notice.empty())
        html += "<p class=note role=alert>" + html_escape(page.notice) + "</p>";
    html += shown == "clock" ? clock_section(page) : shown == "style" ? style_section(page) : shown == "widgets" ? widgets_section(page) : background_section(page);
    html += "</div><div class=foot><a class=\"button quiet\" id=reset href=\"about:newtab?customize=1&amp;restore=1\">Restore defaults</a>"
            "<a class=\"button main\" href=\"about:newtab\">Done</a></div></div>";
    return html;
}

// The page's script: it keeps the time, turns the theme's pictures, and
// carries what is chosen on the page to the shell, putting the parts that
// come back in the place of those they differ from. Without the shell's
// hook (window.sashfoldPage) every choice is still a link that works.
constexpr std::string_view page_script = R"JS((function () {
'use strict';
var ask = window.sashfoldPage, parts = JSON.parse(document.getElementById('marks').textContent);
function by(id) { return document.getElementById(id); }
function pad(n) { return (n < 10 ? '0' : '') + n; }

// The time: what it was as the page was made, and what the clock of the
// computer has gone on by since — so that a computer that slept is not
// behind when it wakes, and a change to summer time is followed.
var began, opened, from, twelve, seconds, day, timer, weather;
// How long ago the shell said what time it is. The page's own clock stands
// still while the computer sleeps, the world's does not: whichever has gone
// further is right.
function passed() { return Math.max(0, Date.now() - opened.getTime(), performance.now() - from); }
function since() { var now = new Date(); return Math.floor(passed() / 1000) + (opened.getTimezoneOffset() - now.getTimezoneOffset()) * 60; }
function setTime(now) { began = now.at; twelve = now.twelve; seconds = now.seconds; timer = now.timer; weather = now.weather; opened = new Date(); from = performance.now(); day = 0; }
function figures(hour, minute, second) {
  return (twelve ? (hour % 12 === 0 ? 12 : hour % 12) : pad(hour)) + ':' + pad(minute) + (second === undefined ? '' : ':' + pad(second)) + (twelve ? (hour < 12 ? ' AM' : ' PM') : '');
}
function greet(h) { return h < 5 ? 'Good night' : h < 12 ? 'Good morning' : h < 18 ? 'Good afternoon' : h < 22 ? 'Good evening' : 'Good night'; }
function say(element, text) { if (element && element.textContent !== text) element.textContent = text; }
function turn(id, degrees) { var hand = by(id); if (hand) hand.style.transform = 'rotate(' + degrees + 'deg)'; }
function show() {
  var gone = since(), total = began + gone, today = Math.floor(total / 86400), at = total - today * 86400;
  var hour = Math.floor(at / 3600), minute = Math.floor(at / 60) % 60, second = at % 60;
  if (today !== day) { day = today; if (ask) { take(asked(view()), true); return; } }
  // The weather is asked after again a second later while it is on its way,
  // and every ten minutes the page is looked at.
  if (ask && !document.hidden && (weather || (by('weather') && passed() >= 600000)) && passed() >= 900) { take(asked(view()), true); return; }
  if (timer.running) {
    var left = timer.left - Math.floor(passed() / 1000);
    if (left <= 0) { timer.running = false; if (ask) { take(asked(view()), false); return; } }
    left = Math.max(0, left);
    say(by('left'), pad(Math.floor(left / 60)) + ':' + pad(left % 60));
    if (by('arc')) by('arc').setAttribute('stroke-dasharray', Math.floor(366 * left / timer.whole) + ' 366');
  }
  say(by('clock'), figures(hour, minute, seconds ? second : undefined));
  var face = by('face');
  if (face) { face.setAttribute('aria-label', figures(hour, minute)); turn('hh', hour % 12 * 30 + minute / 2); turn('mh', minute * 6); turn('sh', second * 6); }
  say(by('greeting'), greet(hour));
  var zones = document.querySelectorAll('.zt'), minutes = Math.floor(total / 60) - Math.floor(began / 60);
  for (var i = 0; i < zones.length; i += 1) {
    var there = Number(zones[i].getAttribute('data-minutes')) + minutes, days = Math.floor(there / 1440);
    there -= days * 1440;
    days += Number(zones[i].getAttribute('data-day')) - today;
    say(zones[i], figures(Math.floor(there / 60), there % 60));
    say(zones[i].parentNode.querySelector('.zd'), days < 0 ? 'Yesterday' : days > 0 ? 'Tomorrow' : '');
  }
}
var ticking = 0;
function tick() {
  clearTimeout(ticking);
  show();
  var every = seconds || timer.running || weather ? 1000 : 60000, into = (began * 1000 + passed()) % every;
  ticking = setTimeout(tick, every - into);
}

// A video out of sight — another tab in front, the window put away — stands
// still, and goes on from there when it is seen again.
function watch() { var film = by('film'); if (!film) return; if (document.hidden) film.pause(); else film.play().catch(function () {}); }
document.addEventListener('visibilitychange', function () {
  watch();
  // (Seen again, the page is as it was last set, in whatever tab that was.)
  if (document.hidden) keepNotes();
  else if (ask) take(asked(view()), false);
  else tick();
});

// The theme's pictures, one after another: twenty-five steps of forty
// milliseconds, a second's crossfade on the top layer; then the bottom layer
// takes the picture over and the top one clears for the next.
var turning = 0;
function rotate() {
  clearTimeout(turning);
  var list = by('turn');
  if (!list) return;
  var pictures = JSON.parse(list.getAttribute('data-pictures')), every = Number(list.getAttribute('data-every')), next = 1, under = by('b0'), over = by('b1');
  function css(url, opacity) { return 'background-image: url("' + url + '"); opacity: ' + opacity; }
  function another() {
    var url = pictures[next], step = 0;
    next = (next + 1) % pictures.length;
    function fade() {
      step += 1;
      over.setAttribute('style', css(url, step / 25));
      if (step < 25) { turning = setTimeout(fade, 40); return; }
      under.setAttribute('style', css(url, 1));
      over.setAttribute('style', css(url, 0));
      turning = setTimeout(another, every);
    }
    turning = setTimeout(fade, 40);
  }
  turning = setTimeout(another, every);
}

// What the panel's addresses say of the panel itself: that it is open.
function view() { return by('rows') ? 'customize=1' : ''; }
// The shell asked, what was being written having been kept first.
function asked(query) { keepNotes(); return ask(query); }
// Where the reader is on the panel, to be there again after it was made anew.
var fields = 'a, input, select, button, textarea';
function called(field) { return field.name || field.getAttribute('data-set') || (field.getAttribute('data-send') || '') + (field.getAttribute('data-number') || '') || field.getAttribute('data-ask') || field.getAttribute('href'); }
function place(id) {
  var on = document.activeElement, alike = by(id).querySelectorAll(fields);
  for (var i = 0; i < alike.length; i += 1) if (alike[i] === on) return { at: i, called: called(on), from: on.selectionStart, to: on.selectionEnd, typed: id === 'widgets' && on.localName === 'input' && on.value !== on.defaultValue ? on.value : '' };
  return null;
}
function back(id, was) {
  if (!was) return;
  var alike = Array.from(by(id).querySelectorAll(fields)), same = alike.find(function (field) { return called(field) === was.called; }) || alike[was.at];
  if (!same) return;
  // (What is half typed on a card is still there after the card was made anew.)
  if (was.typed) same.value = was.typed;
  same.focus({ preventScroll: true });
  if (typeof was.from === 'number' && same.setSelectionRange) same.setSelectionRange(was.from, was.to);
}
function take(answer, quiet) {
  var made = JSON.parse(answer), was = by('rows'), at = was ? was.scrollTop : 0, section = made.section;
  for (var id in made.parts) {
    if (quiet && id === 'side') continue;
    var part = made.parts[id];
    if (parts[id] === part.mark) continue;
    parts[id] = part.mark;
    var focus = id === 'side' || id === 'widgets' ? place(id) : null, items = id === 'widgets' && document.querySelector('.items'), down = items ? items.scrollTop : 0;
    by(id).innerHTML = part.html;
    if (down && document.querySelector('.items')) document.querySelector('.items').scrollTop = down;
    back(id, focus);
    if (id === 'back') { rotate(); watch(); }
    if (id === 'side') {
      var rows = by('rows');
      if (rows && !was) rows.parentNode.className += ' opening';
      if (rows && was && section === parts.section) rows.scrollTop = at;
    }
  }
  if (!quiet) parts.section = section;
  setTime(made.now);
  tick();
}
function go(query) {
  if (ask) take(asked(query), false);
  else location.href = 'about:newtab' + (query ? '?' + query : '');
}
// A change of what is kept on the page, the panel staying as it is.
function change(name, value) { return (view() ? view() + '&' : '') + name + '=' + encodeURIComponent(value); }
function set(key, value) { return 'customize=1&set=' + key + '&to=' + encodeURIComponent(value); }

// A choice shown before it is made: a slider on its way, a color being mixed.
var waiting = '', drawing = 0;
function preview(query) {
  waiting = query;
  if (!drawing && ask) drawing = requestAnimationFrame(function () { drawing = 0; take(asked(waiting + '&preview=1'), true); });
}
function choice(field) {
  var pair = field.closest('[data-pair]');
  if (pair) { var both = pair.querySelectorAll('input'); return set(pair.getAttribute('data-pair'), both[0].value + ',' + both[1].value); }
  var key = field.getAttribute('data-set'), sent = field.getAttribute('data-send'), number = field.getAttribute('data-number');
  return key ? set(key, field.value) : sent ? change(sent, (number ? number + ':' : '') + field.value) : '';
}
var side = by('side');
side.addEventListener('input', function (event) {
  var field = event.target, query = field.localName === 'select' || field.getAttribute('data-send') ? '' : choice(field);
  if (field.type === 'range') field.parentNode.querySelector('output').textContent = field.value + field.getAttribute('data-unit');
  if (query) preview(query);
});
side.addEventListener('change', function (event) {
  var query = choice(event.target);
  if (!query) return;
  if (drawing) { cancelAnimationFrame(drawing); drawing = 0; }
  go(query);
});
side.addEventListener('submit', function (event) {
  if (!ask) return;
  event.preventDefault();
  go(new URLSearchParams(new FormData(event.target)).toString());
});
side.addEventListener('click', function (event) {
  var link = event.target.closest('a');
  if (!link || event.button !== 0 || event.ctrlKey || event.shiftKey || event.metaKey) return;
  event.preventDefault();
  // Everything back as it came is asked about first.
  var doubt = link.id === 'reset' ? 'Click again to restore' : link.getAttribute('data-sure');
  if (doubt && !link.sure) { link.sure = true; link.textContent = doubt; return; }
  go((link.getAttribute('href').split('?')[1] || ''));
});

// The page itself: the widgets, the search box, the shortcuts.
var front = by('front'), written = null, writing = 0;
// What is written in the notes is kept a moment after the last letter,
// and at once when the reader leaves them. The field is not made anew.
function keepNotes() {
  clearTimeout(writing);
  if (written === null || !ask) return;
  var made = JSON.parse(ask(change('notes', written)));
  written = null;
  parts.widgets = made.parts.widgets.mark;
}
front.addEventListener('input', function (event) {
  if (event.target.name !== 'notes') return;
  written = event.target.value;
  clearTimeout(writing);
  writing = setTimeout(keepNotes, 200);
});
front.addEventListener('focusout', function (event) { if (event.target.name === 'notes') keepNotes(); });
window.addEventListener('pagehide', keepNotes);
front.addEventListener('change', function (event) { if (event.target.getAttribute('data-send')) go(choice(event.target)); });
front.addEventListener('submit', function (event) {
  event.preventDefault();
  var field = event.target.querySelector('input');
  var entered = field.value;
  field.value = '';
  if (entered.trim()) go(change(field.name, entered));
});
front.addEventListener('click', function (event) {
  var key = event.target.closest('button');
  if (!key) return;
  if (key.id === 'copy') { copy(key); return; }
  var asked = key.getAttribute('data-ask');
  if (asked) go((view() ? view() + '&' : '') + asked);
});
function copy(key) {
  var lines = Array.from(document.querySelectorAll('.item')).map(function (item) { return (item.classList.contains('done') ? '[x] ' : '[ ] ') + item.querySelector('.words').textContent; });
  var area = document.createElement('textarea');
  area.value = lines.join('\n');
  document.body.appendChild(area);
  area.select();
  var taken = document.execCommand('copy');
  area.remove();
  if (taken) key.textContent = 'Copied';
}
// An item's words changed where they stand.
front.addEventListener('dblclick', function (event) {
  var words = event.target.closest('.words');
  if (!words || words.querySelector('input')) return;
  var field = document.createElement('input'), was = words.textContent, id = words.parentNode.getAttribute('data-id'), over = false;
  field.value = was;
  words.textContent = '';
  words.appendChild(field);
  field.focus();
  field.select();
  function end(keep) {
    if (over) return;
    over = true;
    if (keep && field.value !== was) go(change('todo-text', id + ':' + field.value));
    else words.textContent = was;
  }
  field.addEventListener('blur', function () { end(true); });
  field.addEventListener('keydown', function (event) { if (event.key === 'Enter') end(true); if (event.key === 'Escape') { event.stopPropagation(); end(false); } });
});
document.addEventListener('keydown', function (event) { if (event.key === 'Escape' && by('rows')) go(''); });

var made = parts.now, rows = by('rows');
setTime(made);
if (rows) rows.scrollTop = Number(rows.getAttribute('data-at'));
watch();
rotate();
tick();
})();)JS";

// A part of the page: the element that holds it, by id, and what is in it.
struct Part {
    std::string_view id;
    std::string html;
};
std::vector<Part> parts_of(NewTabPage const& page)
{
    std::vector<Part> parts;
    parts.push_back({ "look", look_of(page) });
    parts.push_back({ "back", back_of(page) });
    parts.push_back({ "stage", stage_of(page) });
    parts.push_back({ "widgets", widgets_of(page) });
    parts.push_back({ "side", side_of(page) });
    return parts;
}

// A mark that is another for other contents (FNV-1a, of 64 bits).
std::string mark_of(std::string_view text)
{
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (unsigned char const c : text)
        hash = (hash ^ c) * 0x100000001b3ull;
    return std::to_string(hash);
}

std::string now_json(NewTabPage const& page)
{
    return "{\"at\":" + std::to_string(page.hour * 3600 + page.minute * 60 + page.second) + ",\"twelve\":"
        + (page.set.new_tab_clock_12h ? "true" : "false") + ",\"seconds\":" + (page.set.new_tab_clock_seconds ? "true" : "false")
        + ",\"weather\":" + (page.weather.waiting ? "true" : "false") + ",\"timer\":{\"left\":" + std::to_string(page.content.timer_left(page.moment)) + ",\"whole\":" + std::to_string(page.content.timer_whole())
        + ",\"running\":" + (page.content.running ? "true" : "false") + "}}";
}

} // namespace

std::vector<std::string_view> new_tab_sections()
{
    std::vector<std::string_view> names;
    for (Section const& section : sections)
        names.push_back(section.name);
    return names;
}

std::string new_tab_date(Settings const& set, int year, int month, int day, int weekday)
{
    static constexpr std::array<std::string_view, 7> weekdays { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static constexpr std::array<std::string_view, 12> months { "January", "February", "March", "April", "May", "June", "July", "August", "September",
        "October", "November", "December" };
    std::string const& format = set.new_tab_date_format;
    std::string const its_month(months[static_cast<std::size_t>(std::clamp(month, 1, 12) - 1)]);
    std::string date;
    if (set.new_tab_day)
        date = weekdays[static_cast<std::size_t>(std::clamp(weekday, 0, 6))];
    if (!set.new_tab_date) {
        if (set.new_tab_year)
            date += (date.empty() ? "" : ", ") + std::to_string(year);
        return date;
    }
    std::string const with_year = set.new_tab_year ? std::to_string(year) : std::string();
    std::string written;
    if (format == "iso")
        written = (with_year.empty() ? "" : with_year + "-") + two_digits(month) + "-" + two_digits(day);
    else if (format == "numbers-month-first")
        written = std::to_string(month) + "/" + std::to_string(day) + (with_year.empty() ? "" : "/" + with_year);
    else if (format == "numbers-day-first")
        written = two_digits(day) + "/" + two_digits(month) + (with_year.empty() ? "" : "/" + with_year);
    else if (format == "day-first")
        written = std::to_string(day) + " " + its_month + (with_year.empty() ? "" : " " + with_year);
    else
        written = its_month + " " + std::to_string(day) + (with_year.empty() ? "" : ", " + with_year);
    // ("Monday 5 January", and a comma in every other way of writing it.)
    return date.empty() ? written : date + (format == "day-first" ? " " : ", ") + written;
}

std::string new_tab_page(NewTabPage const& page)
{
    std::string html = "<!doctype html><html lang=en><head><meta charset=utf-8><title>New Tab</title><style>" + std::string(page_sheet) + "</style>";
    std::string body;
    std::string marks = "{\"section\":" + json_string(page.section) + ",\"now\":" + now_json(page);
    for (Part const& part : parts_of(page)) {
        marks += ",\"" + std::string(part.id) + "\":\"" + mark_of(part.html) + "\"";
        if (part.id == "look")
            html += "<style id=look>" + part.html + "</style>";
        else
            body += std::string(part.id == "stage" ? "<div id=front>" : "") + "<div id=" + std::string(part.id) + ">" + part.html + "</div>"
                + (part.id == "widgets" ? "</div>" : "");
    }
    html += "</head><body>" + body + "<script type=\"application/json\" id=marks>" + marks + "}</script><script>";
    html += page_script;
    return html + "</script></body></html>";
}

std::string new_tab_parts(NewTabPage const& page)
{
    std::string json = "{\"section\":" + json_string(page.section) + ",\"now\":" + now_json(page) + ",\"parts\":{";
    bool first = true;
    for (Part const& part : parts_of(page)) {
        json += std::string(first ? "" : ",") + "\"" + std::string(part.id) + "\":{\"mark\":\"" + mark_of(part.html) + "\",\"html\":"
            + json_string(part.html) + "}";
        first = false;
    }
    return json + "}}";
}

}
