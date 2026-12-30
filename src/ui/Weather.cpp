#include "ui/Weather.h"

#include "core/Json.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>

namespace sashfold::ui {

namespace {

std::string json_text(std::string_view text)
{
    static constexpr char digits[] = "0123456789abcdef";
    std::string out = "\"";
    for (char const c : text) {
        unsigned char const byte = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\')
            (out += '\\') += c;
        else if (byte < 0x20)
            ((out += "\\u00") += digits[byte >> 4]) += digits[byte & 15];
        else
            out += c;
    }
    return out + "\"";
}

// With a point whatever the system's own way of writing numbers.
std::string number(double value, int decimals)
{
    std::array<char, 64> out {};
    auto const [end, error] = std::to_chars(out.data(), out.data() + out.size(), value, std::chars_format::fixed, decimals);
    return error == std::errc() ? std::string(out.data(), end) : "0";
}

std::optional<double> number_of(JsonValue const* value)
{
    return value && value->is_number() && std::isfinite(value->as_number()) ? std::optional(value->as_number()) : std::nullopt;
}
std::optional<double> number_at(JsonValue const* list, std::size_t index)
{
    return list && list->is_array() && index < list->as_array().size() ? number_of(&list->as_array()[index]) : std::nullopt;
}
std::string text_of(JsonValue const* value)
{
    return value && value->is_string() ? value->as_string().substr(0, 200) : std::string();
}

std::optional<WeatherPlace> place_of_json(JsonValue const& value)
{
    WeatherPlace place;
    place.name = text_of(value.get("name"));
    std::optional<double> const latitude = number_of(value.get("latitude"));
    std::optional<double> const longitude = number_of(value.get("longitude"));
    if (place.name.empty() || !latitude || !longitude || std::fabs(*latitude) > 90 || std::fabs(*longitude) > 180)
        return std::nullopt;
    place.latitude = *latitude;
    place.longitude = *longitude;
    return place;
}

// The weekday of "2026-01-05", 0 for Sunday (Sakamoto's method).
std::optional<int> weekday_of(std::string_view date)
{
    int year = 0;
    int month = 0;
    int day = 0;
    auto const read = [&date](std::size_t from, std::size_t length, int& into) {
        auto const [end, error] = std::from_chars(date.data() + from, date.data() + from + length, into);
        return error == std::errc() && end == date.data() + from + length;
    };
    if (date.size() != 10 || date[4] != '-' || date[7] != '-' || !read(0, 4, year) || !read(5, 2, month) || !read(8, 2, day) || year < 1 || month < 1
        || month > 12 || day < 1 || day > 31)
        return std::nullopt;
    static constexpr std::array<int, 12> shifts { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (month < 3)
        --year;
    return (year + year / 4 - year / 100 + year / 400 + shifts[static_cast<std::size_t>(month - 1)] + day) % 7;
}

int code_of(double value) { return value >= 0 && value <= 99 ? static_cast<int>(value) : 3; }

}

std::string weather_search_address(std::string_view words)
{
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string name;
    for (char const c : words) {
        unsigned char const byte = static_cast<unsigned char>(c);
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_')
            name += c;
        else
            ((name += '%') += digits[byte >> 4]) += digits[byte & 15];
    }
    return "https://geocoding-api.open-meteo.com/v1/search?name=" + name + "&count=6&language=en&format=json";
}

std::string weather_forecast_address(WeatherPlace const& place)
{
    return "https://api.open-meteo.com/v1/forecast?latitude=" + number(place.latitude, 2) + "&longitude=" + number(place.longitude, 2)
        + "&current=temperature_2m,apparent_temperature,weather_code,is_day,wind_speed_10m"
          "&daily=weather_code,temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=5";
}

std::optional<std::vector<WeatherPlace>> parse_weather_places(std::string_view json)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    // (Where nothing was found the answer has no results at all, but says
    // how long it took.)
    if (!root || !root->is_object() || root->get("error") || (!root->get("results") && !root->get("generationtime_ms")))
        return std::nullopt;
    std::vector<WeatherPlace> places;
    if (JsonValue const* const results = root->get("results"); results && results->is_array()) {
        for (JsonValue const& one : results->as_array()) {
            std::optional<WeatherPlace> place = place_of_json(one);
            if (!place || places.size() >= 6)
                continue;
            std::string const area = text_of(one.get("admin1"));
            std::string const country = text_of(one.get("country"));
            place->region = area.empty() || area == country ? country : country.empty() ? area : area + ", " + country;
            places.push_back(std::move(*place));
        }
    }
    return places;
}

std::optional<Forecast> parse_forecast(std::string_view json)
{
    std::optional<JsonValue> const root = JsonValue::parse(json);
    JsonValue const* const current = root ? root->get("current") : nullptr;
    JsonValue const* const daily = root ? root->get("daily") : nullptr;
    if (!current || !daily)
        return std::nullopt;
    std::optional<double> const temperature = number_of(current->get("temperature_2m"));
    std::optional<double> const code = number_of(current->get("weather_code"));
    if (!temperature || !code)
        return std::nullopt;
    Forecast forecast;
    forecast.temperature = *temperature;
    forecast.feels_like = number_of(current->get("apparent_temperature")).value_or(*temperature);
    forecast.wind = number_of(current->get("wind_speed_10m")).value_or(0);
    forecast.code = code_of(*code);
    forecast.is_day = number_of(current->get("is_day")).value_or(1) != 0;
    JsonValue const* const dates = daily->get("time");
    if (dates && dates->is_array()) {
        for (std::size_t i = 0; i < dates->as_array().size() && forecast.days.size() < 7; ++i) {
            // (A day the source has nothing for is left out, not shown as
            // zero degrees.)
            std::optional<int> const weekday = weekday_of(text_of(&dates->as_array()[i]));
            std::optional<double> const day_code = number_at(daily->get("weather_code"), i);
            std::optional<double> const high = number_at(daily->get("temperature_2m_max"), i);
            std::optional<double> const low = number_at(daily->get("temperature_2m_min"), i);
            if (weekday && day_code && high && low)
                forecast.days.push_back({ *weekday, code_of(*day_code), *high, *low });
        }
    }
    return forecast.days.empty() ? std::nullopt : std::optional(std::move(forecast));
}

WeatherCondition weather_condition(int code, bool is_day, double wind_kmh)
{
    auto const either = [is_day](std::string_view words, std::string_view day, std::string_view night) {
        return WeatherCondition { words, is_day ? day : night };
    };
    if (code >= 0 && code <= 3 && wind_kmh >= 40)
        return wind_kmh >= 62 ? either("Very windy", "very-windy", "very-windy-night") : either("Windy", "windy", "windy-night");
    switch (code) {
    case 0: return is_day ? WeatherCondition { "Sunny", "sunny-day" } : WeatherCondition { "Clear", "clear-night" };
    case 1: return is_day ? WeatherCondition { "Mostly sunny", "mostly-sunny" } : WeatherCondition { "Mostly clear", "fair-night" };
    case 2: return either("Partly cloudy", "partly-cloudy", "partly-cloudy-night");
    case 45: return either("Fog", "fog", "fog-night");
    case 48: return either("Freezing fog", "fog", "fog-night");
    case 51: return either("Light drizzle", "drizzle", "light-rain-night");
    case 53: return either("Drizzle", "drizzle", "light-rain-night");
    case 55: return either("Heavy drizzle", "drizzle", "light-rain-night");
    case 56:
    case 57: return either("Freezing drizzle", "freezing-rain", "freezing-rain-night");
    case 61: return either("Light rain", "light-rain", "light-rain-night");
    case 63: return either("Rain", "moderate-rain", "moderate-rain-night");
    case 65: return either("Heavy rain", "heavy-rain", "heavy-rain-night");
    case 66:
    case 67: return either("Freezing rain", "freezing-rain", "freezing-rain-night");
    case 71: return either("Light snow", "light-snow", "snow-night");
    case 73: return either("Snow", "moderate-snow", "snow-night");
    case 75: return either("Heavy snow", "heavy-snow", "heavy-snow-night");
    case 77: return either("Snow grains", "ice-pellets", "ice-pellets-night");
    case 80: return either("Light showers", "showers", "showers-night");
    case 81: return either("Showers", "showers", "showers-night");
    case 82: return either("Heavy showers", "heavy-rain", "heavy-rain-night");
    case 85: return either("Snow showers", "snow-showers", "snow-night");
    case 86: return either("Heavy snow showers", "heavy-snow", "heavy-snow-night");
    case 95: return either("Thunderstorms", "thunderstorm", "thunderstorm-night");
    case 96:
    case 99: return either("Thunderstorms with hail", "heavy-thunderstorm", "severe-thunderstorm-night");
    // (3, and a code newer than this table: a cloud is the least wrong.)
    default: return either("Cloudy", "cloudy", "cloudy-night");
    }
}

std::string degrees_text(double celsius, bool fahrenheit)
{
    return std::to_string(std::lround(fahrenheit ? celsius * 9 / 5 + 32 : celsius)) + "\xC2\xB0";
}

WeatherReport WeatherDesk::report() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    WeatherReport report = m_report;
    report.waiting = !m_asking.empty();
    return report;
}

void WeatherDesk::search(std::string_view words)
{
    std::size_t const from = words.find_first_not_of(" \t\r\n");
    if (from == std::string_view::npos)
        return;
    words = words.substr(from, std::min<std::size_t>(words.find_last_not_of(" \t\r\n") + 1 - from, 100));
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_report.found.clear();
    m_report.note.clear();
    m_asking = weather_search_address(words);
    m_put = false;
    m_searching = true;
}

bool WeatherDesk::choose(std::size_t index)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (index >= m_report.found.size())
        return false;
    WeatherPlace place = m_report.found[index];
    m_report = {};
    m_report.place = std::move(place);
    m_asking.clear();
    m_failures = 0;
    m_not_before = 0;
    ++m_changes;
    return true;
}

void WeatherDesk::forget()
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_report = {};
    m_asking.clear();
    m_failures = 0;
    m_not_before = 0;
    ++m_changes;
}

bool WeatherDesk::wanted(std::int64_t now)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (!m_asking.empty())
        return !m_put;
    // (A forecast from the future is one from before the clock was set
    // back: as good as none.)
    bool const fresh = m_report.forecast && now >= m_report.taken && now - m_report.taken < weather_kept_for;
    if (!m_report.place || fresh || (now < m_not_before && m_not_before - now <= 3600))
        return false;
    m_asking = weather_forecast_address(*m_report.place);
    m_put = false;
    m_searching = false;
    return true;
}

std::optional<std::string> WeatherDesk::take_question()
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    if (m_asking.empty() || m_put)
        return std::nullopt;
    m_put = true;
    return m_asking;
}

void WeatherDesk::answer(std::optional<std::string> body, std::int64_t now)
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    // (An answer to a question that was given up, or put another way since,
    // is nobody's.)
    if (m_asking.empty() || !m_put)
        return;
    m_asking.clear();
    m_put = false;
    if (m_searching) {
        std::optional<std::vector<WeatherPlace>> places = body ? parse_weather_places(*body) : std::nullopt;
        if (!places)
            m_report.note = "The weather service could not be reached. Try again in a while.";
        else if (places->empty())
            m_report.note = "No place was found by that name.";
        else
            m_report.found = std::move(*places);
        return;
    }
    if (std::optional<Forecast> forecast = body ? parse_forecast(*body) : std::nullopt) {
        m_report.forecast = std::move(forecast);
        m_report.taken = now;
        m_report.note.clear();
        m_failures = 0;
        m_not_before = 0;
        return;
    }
    // Five minutes, then twice as long each time, an hour at most.
    m_not_before = now + std::min<std::int64_t>(3600, std::int64_t { 300 } << std::min(m_failures, 4));
    ++m_failures;
    m_report.note = "The forecast could not be had.";
}

std::string WeatherDesk::json() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    std::string out = "{\n  \"version\": 1";
    if (m_report.place) {
        WeatherPlace const& place = *m_report.place;
        out += ",\n  \"place\": { \"name\": " + json_text(place.name) + ", \"region\": " + json_text(place.region) + ", \"latitude\": " + number(place.latitude, 4)
            + ", \"longitude\": " + number(place.longitude, 4) + " }";
    }
    return out + "\n}\n";
}

bool WeatherDesk::restore(std::string_view text)
{
    std::optional<JsonValue> const root = JsonValue::parse(text);
    if (!root || !root->is_object())
        return false;
    std::optional<WeatherPlace> place;
    if (JsonValue const* const kept = root->get("place")) {
        place = place_of_json(*kept);
        if (place)
            place->region = text_of(kept->get("region"));
    }
    std::lock_guard<std::mutex> const lock(m_mutex);
    m_report = {};
    m_report.place = std::move(place);
    m_asking.clear();
    return true;
}

std::uint64_t WeatherDesk::changes() const
{
    std::lock_guard<std::mutex> const lock(m_mutex);
    return m_changes;
}

}
