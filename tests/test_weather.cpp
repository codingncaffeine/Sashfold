#include "Test.h"

#include "core/Json.h"
#include "ui/Weather.h"

#include <filesystem>
#include <string>

// The new-tab page's weather without the network: what is asked, how an
// answer is read (and that one that is broken, or is about nothing, is not
// taken for a forecast), what each kind of weather is called and pictured,
// and when a question is put again.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

bool holds(std::string const& text, std::string_view part) { return text.find(part) != std::string::npos; }

constexpr std::string_view places_answer = R"({"results":[
  {"id":1,"name":"Springfield","latitude":39.80172,"longitude":-89.64371,"admin1":"Illinois","country":"United States"},
  {"id":2,"name":"Nowhere","latitude":139.8,"longitude":0,"country":"None"},
  {"id":3,"name":"Monaco","latitude":43.73718,"longitude":7.42145,"admin1":"Monaco","country":"Monaco"},
  {"id":4,"name":"Pole","latitude":-90,"longitude":0}],"generationtime_ms":0.5})";

constexpr std::string_view forecast_answer = R"({"latitude":39.8,"longitude":-89.6,"timezone":"America/Chicago",
  "current":{"time":"2026-01-05T09:30","interval":900,"temperature_2m":-3.4,"apparent_temperature":-9.6,"weather_code":71,"is_day":1,"wind_speed_10m":21.3},
  "daily":{"time":["2026-01-05","2026-01-06","2026-01-07"],"weather_code":[73,3,null],"temperature_2m_max":[-1.2,2.6,4],"temperature_2m_min":[-8.8,-4.5,0]}})";

}

int main(int argc, char** argv)
{
    // The questions. What was typed is one value of the address, whatever is
    // in it; a place is told to a hundredth of a degree.
    {
        CHECK(holds(weather_search_address("New York"), "/v1/search?name=New%20York&count="));
        CHECK(holds(weather_search_address("a&b=c#d\xC3\xA9"), "?name=a%26b%3Dc%23d%C3%A9&count="));
        std::string const asked = weather_forecast_address({ "Springfield", "", 39.80172, -89.64371 });
        CHECK(holds(asked, "?latitude=39.80&longitude=-89.64&current=temperature_2m,"));
        CHECK(!holds(asked, "Springfield"));
        CHECK(asked.starts_with("https://") && weather_search_address("x").starts_with("https://"));
    }

    // The places found: those with somewhere to be, a region said once.
    {
        std::optional<std::vector<WeatherPlace>> const places = parse_weather_places(places_answer);
        CHECK(places && places->size() == 3);
        if (places && places->size() == 3) {
            CHECK_EQ((*places)[0].region, std::string("Illinois, United States"));
            CHECK_EQ((*places)[1].region, std::string("Monaco"));
            CHECK_EQ((*places)[2].region, std::string());
        }
        std::optional<std::vector<WeatherPlace>> const none = parse_weather_places(R"({"generationtime_ms":0.4})");
        CHECK(none && none->empty());
        for (std::string_view const bad : { "", "<html>", "[]", "{}", R"({"error":true,"reason":"no"})" })
            CHECK(!parse_weather_places(bad));
    }

    // The forecast: a day the source has nothing for is not there.
    {
        std::optional<Forecast> const forecast = parse_forecast(forecast_answer);
        CHECK(forecast.has_value());
        if (forecast) {
            CHECK(forecast->temperature == -3.4 && forecast->feels_like == -9.6 && forecast->wind == 21.3 && forecast->code == 71 && forecast->is_day);
            CHECK_EQ(forecast->days.size(), std::size_t { 2 });
            CHECK(forecast->days[0].weekday == 1 && forecast->days[0].high == -1.2 && forecast->days[0].low == -8.8 && forecast->days[0].code == 73);
            CHECK_EQ(forecast->days[1].weekday, 2);
        }
        for (std::string_view const bad : { "", "null", "{}", R"({"error":true,"reason":"Latitude must be in range"})",
                 R"({"current":{"temperature_2m":null,"weather_code":1},"daily":{"time":["2026-01-05"],"weather_code":[1],"temperature_2m_max":[1],"temperature_2m_min":[0]}})",
                 R"({"current":{"temperature_2m":1,"weather_code":1},"daily":{"time":[],"weather_code":[]}})",
                 R"({"current":{"temperature_2m":1,"weather_code":1},"daily":{"time":["soon"],"weather_code":[1],"temperature_2m_max":[1],"temperature_2m_min":[0]}})" })
            CHECK(!parse_forecast(bad));
    }

    // What the weather is called, by day and by night, and in the wind.
    {
        CHECK_EQ(weather_condition(0, true).words, std::string_view("Sunny"));
        CHECK_EQ(weather_condition(0, false).picture, std::string_view("clear-night"));
        CHECK_EQ(weather_condition(2, true, 45).words, std::string_view("Windy"));
        CHECK_EQ(weather_condition(63, true, 45).words, std::string_view("Rain"));
        // Each has its picture among those that ship.
        CHECK(argc > 1);
        for (int code = 0; argc > 1 && code < 100; ++code) {
            for (double const wind : { 0.0, 45.0, 70.0 }) {
                CHECK(std::filesystem::exists(std::filesystem::path(argv[1]) / (std::string(weather_condition(code, true, wind).picture) + ".png")));
                CHECK(std::filesystem::exists(std::filesystem::path(argv[1]) / (std::string(weather_condition(code, false, wind).picture) + ".png")));
            }
        }
        CHECK_EQ(weather_condition(42, true).words, std::string_view("Cloudy"));
        CHECK_EQ(degrees_text(-3.4, false), std::string("-3\xC2\xB0"));
        CHECK_EQ(degrees_text(-0.4, false), std::string("0\xC2\xB0"));
        CHECK_EQ(degrees_text(20, true), std::string("68\xC2\xB0"));
    }

    // The desk: nothing is asked without a place; a place is looked for and
    // chosen; its forecast is asked for once, kept half an hour, and asked
    // for again after a while that grows when it could not be had.
    {
        WeatherDesk desk;
        CHECK(!desk.wanted(1000) && !desk.take_question());
        desk.search("   ");
        CHECK(!desk.take_question());
        desk.search(" Springfield ");
        CHECK(desk.report().waiting);
        std::optional<std::string> asked = desk.take_question();
        CHECK(asked && holds(*asked, "name=Springfield&"));
        CHECK(!desk.take_question()); // once
        desk.answer(std::string(places_answer), 1000);
        CHECK(!desk.report().waiting && desk.report().found.size() == 3);
        CHECK(!desk.choose(3) && desk.choose(0));
        CHECK_EQ(desk.changes(), std::uint64_t { 1 });
        CHECK(desk.report().found.empty());
        CHECK(desk.wanted(1000));
        asked = desk.take_question();
        CHECK(asked && holds(*asked, "latitude=39.80"));
        CHECK(!desk.wanted(1001)); // it is out already
        desk.answer(std::string(forecast_answer), 1010);
        CHECK(desk.report().forecast.has_value());
        CHECK(!desk.wanted(1010 + weather_kept_for - 1));
        CHECK(desk.wanted(1010 + weather_kept_for));
        // It fails: the last forecast stays, and five minutes pass, then ten.
        CHECK(desk.take_question().has_value());
        desk.answer(std::nullopt, 3000);
        CHECK(desk.report().forecast && !desk.report().note.empty());
        CHECK(!desk.wanted(3299) && desk.wanted(3300));
        CHECK(desk.take_question().has_value());
        desk.answer(std::string("<html>a proxy's page</html>"), 3300);
        CHECK(!desk.wanted(3899) && desk.wanted(3900));
        // The clock set back does not leave the page waiting for the day it was.
        CHECK(desk.take_question().has_value());
        desk.answer(std::string(forecast_answer), 900000);
        CHECK(desk.wanted(5000));
        // An answer to a question that was given up is nobody's.
        CHECK(desk.take_question().has_value());
        desk.forget();
        desk.answer(std::string(forecast_answer), 5001);
        CHECK(!desk.report().place && !desk.report().forecast && !desk.wanted(5002));
        desk.search("one");
        CHECK(desk.take_question().has_value());
        desk.search("two");
        desk.answer(std::string(places_answer), 5003);
        CHECK(desk.report().found.empty() && desk.report().waiting);
        asked = desk.take_question();
        CHECK(asked && holds(*asked, "name=two&"));
        desk.answer(std::string(R"({"generationtime_ms":0.4})"), 5004);
        CHECK_EQ(desk.report().note, std::string("No place was found by that name."));
    }

    // The profile's file: the place, and nothing where there is none.
    {
        WeatherDesk desk;
        CHECK(JsonValue::parse(desk.json()).has_value() && !holds(desk.json(), "place"));
        desk.search("x");
        desk.take_question();
        desk.answer(std::string(places_answer), 0);
        CHECK(desk.choose(0));
        WeatherDesk again;
        CHECK(again.restore(desk.json()));
        CHECK_EQ(again.json(), desk.json());
        CHECK(again.report().place && again.report().place->region == "Illinois, United States");
        CHECK(again.changes() == 0 && again.wanted(1));
        CHECK(!again.restore("[") && again.report().place.has_value());
        CHECK(again.restore(R"({"place":{"name":"X","latitude":"1","longitude":2}})") && !again.report().place);
    }

    return sashfold::test::report("weather");
}
