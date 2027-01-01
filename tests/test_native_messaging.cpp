// Native messaging (ext/NativeHosts.h): a host found by its manifest and
// started for an extension it allows, messages both ways over a port, one
// message and its answer, and each way of not being had refused in the
// words scripts are written against.
// Arguments: the extensions' fixtures, the built echo host, and a folder of
// the test's own.
#include "core/Json.h"
#include "ext/Api.h"
#include "ext/NativeHosts.h"
#include "ext/Store.h"
#include "Test.h"
#include "platform/Confine.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace sashfold;
using namespace sashfold::ext;

namespace {

// What the context has been sent, waited for until it holds `wanted` or a
// few seconds have gone: a host answers in its own time.
std::string heard(Bus& bus, std::uint64_t context, std::string_view wanted)
{
    std::string all;
    auto const until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < until) {
        for (std::string const& event : bus.take(context))
            all += event + "\n";
        if (all.find(wanted) != std::string::npos)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return all;
}

std::string json_text(std::string const& text)
{
    return json_quoted(text);
}

}

int main(int argc, char** argv)
{
    if (argc < 4)
        return test::report("test_native_messaging (needs the fixtures, the echo host and a folder)");
    // As the browser has it: a process split off to start the programs, and
    // then the right to start any given up here.
    set_native_host_folders({ (std::filesystem::path(argv[3]) / "hosts").string() });
#if defined(__linux__)
    CHECK(platform::split_off_program_starter(&program_of_native_host));
    if (platform::forbid_new_programs())
        CHECK(platform::ChildProcess::start(argv[2], {}) == nullptr);
#endif
    std::string const fixtures = argv[1];
    std::filesystem::path const echo = std::filesystem::absolute(argv[2]);
    std::filesystem::path const work = argv[3];
    std::error_code error;
    std::filesystem::remove_all(work, error);
    std::filesystem::create_directories(work / "profile", error);
    std::filesystem::create_directories(work / "hosts", error);

    Store store;
    store.set_directory((work / "profile").string());
    std::optional<std::string> const toolbox = store.install(fixtures + "/toolbox", 1000);
    std::optional<std::string> const plain = store.install(fixtures + "/buttoned", 1000);
    CHECK(toolbox.has_value() && plain.has_value());
    if (!toolbox || !plain)
        return test::report("test_native_messaging");
    auto const write_manifest = [&](std::string const& name, std::string const& path, std::string const& allowed) {
        std::ofstream out(work / "hosts" / (name + ".json"), std::ios::binary | std::ios::trunc);
        out << "{\"name\":" << json_text(name) << ",\"description\":\"a test's host\",\"path\":" << json_text(path)
            << ",\"type\":\"stdio\",\"allowed_origins\":[" << json_text(allowed) << "]}";
    };
    std::string const origin = "chrome-extension://" + *toolbox + "/";
    write_manifest("com.example.echo", echo.string(), origin);
    write_manifest("com.example.others", echo.string(), "chrome-extension://aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa/");
    write_manifest("com.example.gone", (work / "hosts" / "no-such-program").string(), origin);
    // (A manifest beside its program names it by a path that is not whole.)
    std::filesystem::copy_file(echo, work / "hosts" / echo.filename(), std::filesystem::copy_options::overwrite_existing, error);
    write_manifest("com.example.beside", echo.filename().string(), origin);

    Bus& bus = store.bus();
    Context page;
    page.extension = *toolbox;
    page.url = origin + "popup.html";
    std::uint64_t const caller = bus.join(page, nullptr);
    auto const call = [&](std::string_view method, std::string const& args) { return answer_call(store, caller, method, args); };

    // --- A port to the host: what is posted comes back, with how it was started
    ApiAnswer const connected = call("runtime.connectNative", R"({"name":"com.example.echo"})");
    CHECK(connected.error.empty());
    std::optional<JsonValue> const told = JsonValue::parse(connected.json);
    std::uint64_t const port = told && told->get("port") ? static_cast<std::uint64_t>(told->get("port")->as_number()) : 0;
    CHECK(port != 0);
    CHECK(store.native_ports().owns(port));
    CHECK(call("port.post", "{\"port\":" + std::to_string(port) + R"(,"message":"{\"hello\":[1,\"two\"]}"})").error.empty());
    std::string events = heard(bus, caller, "\"echo\"");
    CHECK(events.find("{\"type\":\"port.message\",\"port\":" + std::to_string(port) + ",\"message\":{\"echo\":{\"hello\":[1,\"two\"]},\"arguments\":[\""
            + origin + "\"]}}")
        != std::string::npos);
    // Another part of the extension, or of another one, has no say over it.
    std::uint64_t const stranger = bus.join(page, nullptr);
    answer_call(store, stranger, "port.post", "{\"port\":" + std::to_string(port) + R"(,"message":"\"stranger\""})");
    answer_call(store, stranger, "port.disconnect", "{\"port\":" + std::to_string(port) + "}");
    CHECK(store.native_ports().owns(port));
    // A second message on the same port, to the same program.
    CHECK(call("port.post", "{\"port\":" + std::to_string(port) + R"(,"message":"\"again\""})").error.empty());
    events = heard(bus, caller, "again");
    CHECK(events.find("stranger") == std::string::npos);
    CHECK(events.find("\"message\":{\"echo\":\"again\"") != std::string::npos);
    // What is no JSON ends the port, as a host that went away does.
    CHECK(call("port.post", "{\"port\":" + std::to_string(port) + R"(,"message":"{\"garbage\":true}"})").error.empty());
    events = heard(bus, caller, "port.disconnect");
    CHECK(events.find("{\"type\":\"port.disconnect\",\"port\":" + std::to_string(port) + ",\"error\":\"Native host has exited.\"}") != std::string::npos);
    CHECK(!store.native_ports().owns(port));

    // --- The host told to go ends, and the port hears that it went
    ApiAnswer const second = call("runtime.connectNative", R"({"name":"com.example.beside"})");
    CHECK(second.error.empty());
    std::optional<JsonValue> const second_told = JsonValue::parse(second.json);
    std::uint64_t const second_port = second_told && second_told->get("port") ? static_cast<std::uint64_t>(second_told->get("port")->as_number()) : 0;
    CHECK(call("port.post", "{\"port\":" + std::to_string(second_port) + R"(,"message":"{\"quit\":true}"})").error.empty());
    events = heard(bus, caller, "port.disconnect");
    CHECK(events.find("\"port\":" + std::to_string(second_port) + ",\"error\":\"Native host has exited.\"") != std::string::npos);

    // --- The extension closing the port ends the host, and is told nothing
    ApiAnswer const third = call("runtime.connectNative", R"({"name":"com.example.echo"})");
    std::optional<JsonValue> const third_told = JsonValue::parse(third.json);
    std::uint64_t const third_port = third_told && third_told->get("port") ? static_cast<std::uint64_t>(third_told->get("port")->as_number()) : 0;
    CHECK(third_port != 0);
    CHECK(call("port.disconnect", "{\"port\":" + std::to_string(third_port) + "}").error.empty());
    for (int tries = 0; tries < 400 && store.native_ports().owns(third_port); ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(!store.native_ports().owns(third_port));
    {
        std::string after;
        for (std::string const& event : bus.take(caller))
            after += event;
        CHECK(after.find("\"port\":" + std::to_string(third_port)) == std::string::npos);
    }

    // --- One message and its one answer
    ApiAnswer const once = call("runtime.sendNativeMessage", R"({"name":"com.example.echo","message":"{\"one\":1}"})");
    CHECK(once.error.empty());
    CHECK(once.pending != 0);
    events = heard(bus, caller, "\"reply\"");
    CHECK(events.find("{\"type\":\"reply\",\"id\":" + std::to_string(once.pending) + ",\"result\":{\"echo\":{\"one\":1},\"arguments\":[\"" + origin + "\"]}}")
        != std::string::npos);
    // A host that ends without an answer.
    ApiAnswer const silent = call("runtime.sendNativeMessage", R"({"name":"com.example.echo","message":"{\"quit\":true}"})");
    events = heard(bus, caller, "\"reply\"");
    CHECK(events.find("{\"type\":\"reply\",\"id\":" + std::to_string(silent.pending) + ",\"error\":\"Native host has exited.\"}") != std::string::npos);

    // --- Not to be had
    CHECK_EQ(call("runtime.connectNative", R"({"name":"com.example.nowhere"})").error, std::string("Specified native messaging host not found."));
    CHECK_EQ(call("runtime.connectNative", R"({"name":"com.example.gone"})").error, std::string("Specified native messaging host not found."));
    CHECK_EQ(call("runtime.connectNative", R"({"name":"com.example.others"})").error, std::string("Access to the specified native messaging host is forbidden."));
    for (char const* const bad : { "Com.Example.Echo", "../com.example.echo", "com..example", ".com", "com.example.", "", "com/example" }) {
        CHECK_EQ(call("runtime.connectNative", "{\"name\":" + json_text(bad) + "}").error, std::string("Invalid native messaging host name specified."));
        CHECK_EQ(call("runtime.sendNativeMessage", "{\"name\":" + json_text(bad) + ",\"message\":\"1\"}").error,
            std::string("Invalid native messaging host name specified."));
    }
    // An extension that did not ask for it has none of it.
    Context other;
    other.extension = *plain;
    std::uint64_t const outsider = bus.join(other, nullptr);
    CHECK_EQ(answer_call(store, outsider, "runtime.connectNative", R"({"name":"com.example.echo"})").error,
        std::string("The extension's manifest does not ask for nativeMessaging."));
    // Nor is it for a script in a page of the web.
    Context content = page;
    content.kind = ContextKind::Content;
    std::uint64_t const in_page = bus.join(content, nullptr);
    CHECK_EQ(answer_call(store, in_page, "runtime.connectNative", R"({"name":"com.example.echo"})").error,
        std::string("runtime.connectNative is not for a script in a page."));

    // --- A context that goes takes its hosts with it
    ApiAnswer const held = call("runtime.connectNative", R"({"name":"com.example.echo"})");
    std::optional<JsonValue> const held_told = JsonValue::parse(held.json);
    std::uint64_t const held_port = held_told && held_told->get("port") ? static_cast<std::uint64_t>(held_told->get("port")->as_number()) : 0;
    CHECK(store.native_ports().owns(held_port));
    store.native_ports().left(caller);
    for (int tries = 0; tries < 400 && store.native_ports().owns(held_port); ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    CHECK(!store.native_ports().owns(held_port));

    set_native_host_folders({});
    std::filesystem::remove_all(work, error);
    return test::report("test_native_messaging");
}
