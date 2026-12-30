#pragma once

// The new-tab page's weather: a place the reader names, and the forecast
// for it. Off until the widget is put on the page, and nothing is asked
// before a place is named.
//
// The forecasts come from Open-Meteo, which every copy of the browser asks
// for itself: no key, no account, no server of the project's in between.
// What it is told is what was typed when a place is looked for, and the
// place's coordinates to a hundredth of a degree when its weather is asked
// for. A forecast is kept for half an hour, and one that could not be had
// is asked for again after a while that grows. The data is CC BY 4.0, so
// the card and the panel say whose it is.
//
// What is here is everything but the network: the questions as addresses,
// the answers read, and what is kept in the profile (weather.json). The
// host puts the questions and brings the answers.

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sashfold::ui {

inline constexpr std::string_view weather_source_address = "https://open-meteo.com/";
inline constexpr std::int64_t weather_kept_for = 30 * 60; // seconds

struct WeatherPlace {
    std::string name; // "Oslo"
    std::string region; // "Oslo, Norway"; empty where the source has none
    double latitude = 0;
    double longitude = 0;
    bool operator==(WeatherPlace const&) const = default;
};

struct Forecast {
    struct Day {
        int weekday = 0; // 0 Sunday
        int code = 0;
        double high = 0; // Celsius, as all of it is
        double low = 0;
    };
    double temperature = 0;
    double feels_like = 0;
    double wind = 0; // km/h
    int code = 0; // the WMO's for the weather
    bool is_day = true;
    std::vector<Day> days; // from today on; at least one
};

std::string weather_search_address(std::string_view words);
std::string weather_forecast_address(WeatherPlace const&);
// The places an answer names, best first; nothing where it is no answer.
std::optional<std::vector<WeatherPlace>> parse_weather_places(std::string_view json);
std::optional<Forecast> parse_forecast(std::string_view json);

// What a code is called, and the picture for it: a file's name without its
// ending.
struct WeatherCondition {
    std::string_view words;
    std::string_view picture;
};
WeatherCondition weather_condition(int code, bool is_day, double wind_kmh = 0);
// "72°", in the unit the reader takes.
std::string degrees_text(double celsius, bool fahrenheit);

// What the page is shown.
struct WeatherReport {
    std::optional<WeatherPlace> place;
    std::optional<Forecast> forecast; // the last one had, however old
    std::int64_t taken = 0; // when it was had
    std::vector<WeatherPlace> found; // to choose from, after a search
    std::string note; // why there is no answer
    bool waiting = false; // a question is out
};

// The place, its forecast and the question that is out: one for the window
// and every page's engine, which may ask from threads of their own.
class WeatherDesk {
public:
    WeatherReport report() const;
    // Looks for a place by name. (Nothing for no words.)
    void search(std::string_view words);
    // Takes one of the places found; false where there is no such one.
    bool choose(std::size_t index);
    // No place: nothing is asked any more.
    void forget();
    // The page that shows the weather is in front: a forecast is due if the
    // one kept is old. True when there is a question to put.
    bool wanted(std::int64_t now);

    // The host's side: the address to ask next, once; and what came of it
    // (nothing where the question failed).
    std::optional<std::string> take_question();
    void answer(std::optional<std::string> body, std::int64_t now);

    std::string json() const;
    bool restore(std::string_view text);
    std::uint64_t changes() const;

private:
    mutable std::mutex m_mutex;
    WeatherReport m_report;
    std::string m_asking; // the question, waiting to be put or answered
    bool m_put = false; // the host has it
    bool m_searching = false; // it is a search, not a forecast
    int m_failures = 0;
    std::int64_t m_not_before = 0;
    std::uint64_t m_changes = 0;
};

}
