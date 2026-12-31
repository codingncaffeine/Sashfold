#include "ext/NativeHosts.h"

#include "core/Json.h"
#include "ext/Api.h"
#include "ext/Store.h"
#include "platform/Process.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace sashfold::ext {

namespace {

ApiAnswer failed(std::string words)
{
    ApiAnswer answer;
    answer.error = std::move(words);
    return answer;
}

std::mutex& folders_mutex()
{
    static std::mutex mutex;
    return mutex;
}
std::vector<std::string>& test_folders()
{
    static std::vector<std::string> folders;
    return folders;
}

// A host's name: lowercase letters, digits, underscores and dots, no dot at
// either end and no two together. Nothing else is ever looked for on disk.
bool host_name_ok(std::string_view name)
{
    if (name.empty() || name.front() == '.' || name.back() == '.')
        return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        char const c = name[i];
        bool const plain = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!plain && !(c == '.' && name[i - 1] != '.'))
            return false;
    }
    return true;
}

#if !defined(_WIN32)
std::string environment(char const* name)
{
    char const* const value = std::getenv(name);
    return value ? std::string(value) : std::string();
}
#endif

#if defined(_WIN32)
// The manifest's path as the registry names it for that browser, under the
// reader's own keys and then the machine's.
std::optional<std::string> registry_manifest(bool firefox, std::string_view name)
{
    std::wstring key = firefox ? L"Software\\Mozilla\\NativeMessagingHosts\\" : L"Software\\Google\\Chrome\\NativeMessagingHosts\\";
    key.append(name.begin(), name.end());
    for (HKEY const root : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE }) {
        wchar_t path[1024];
        DWORD size = sizeof path;
        if (RegGetValueW(root, key.c_str(), nullptr, RRF_RT_REG_SZ, nullptr, path, &size) != ERROR_SUCCESS)
            continue;
        int const length = WideCharToMultiByte(CP_UTF8, 0, path, -1, nullptr, 0, nullptr, nullptr);
        if (length <= 1)
            continue;
        std::string out(static_cast<std::size_t>(length - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, path, -1, out.data(), length, nullptr, nullptr);
        return out;
    }
    return std::nullopt;
}
#endif

// Where a browser of that kind keeps its hosts' manifests on this system.
std::vector<std::string> system_folders(bool firefox)
{
    std::vector<std::string> folders;
#if defined(_WIN32)
    (void)firefox; // named by the registry there, one host at a time
#elif defined(__APPLE__)
    std::string const home = environment("HOME");
    if (firefox) {
        if (!home.empty())
            folders.push_back(home + "/Library/Application Support/Mozilla/NativeMessagingHosts");
        folders.push_back("/Library/Application Support/Mozilla/NativeMessagingHosts");
    } else {
        for (char const* const browser : { "Google/Chrome", "Chromium" }) {
            if (!home.empty())
                folders.push_back(home + "/Library/Application Support/" + browser + "/NativeMessagingHosts");
            folders.push_back(std::string("/Library/") + browser + "/NativeMessagingHosts");
        }
    }
#else
    std::string const home = environment("HOME");
    if (firefox) {
        if (!home.empty())
            folders.push_back(home + "/.mozilla/native-messaging-hosts");
        for (char const* const shared : { "/usr/lib/mozilla/native-messaging-hosts", "/usr/lib64/mozilla/native-messaging-hosts",
                 "/usr/share/mozilla/native-messaging-hosts" })
            folders.emplace_back(shared);
    } else {
        std::string config = environment("XDG_CONFIG_HOME");
        if (config.empty() && !home.empty())
            config = home + "/.config";
        if (!config.empty()) {
            folders.push_back(config + "/google-chrome/NativeMessagingHosts");
            folders.push_back(config + "/chromium/NativeMessagingHosts");
        }
        folders.emplace_back("/etc/opt/chrome/native-messaging-hosts");
        folders.emplace_back("/etc/chromium/native-messaging-hosts");
    }
#endif
    return folders;
}

std::optional<std::string> file_text(std::filesystem::path const& path)
{
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error) || std::filesystem::file_size(path, error) > (1u << 20))
        return std::nullopt;
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return std::nullopt;
    std::stringstream text;
    text << in.rdbuf();
    return text.str();
}

// A message as the pipe carries it.
std::vector<std::uint8_t> framed(std::string_view json)
{
    std::uint32_t const length = static_cast<std::uint32_t>(json.size());
    std::vector<std::uint8_t> out(sizeof length + json.size());
    std::memcpy(out.data(), &length, sizeof length);
    std::memcpy(out.data() + sizeof length, json.data(), json.size());
    return out;
}

// The next message a host sends, as JSON text; nothing when it ended, sent
// more than a host may, or sent what is no JSON.
std::optional<std::string> next_message(platform::ChildProcess& host)
{
    std::uint32_t length = 0;
    std::uint8_t head[sizeof length];
    if (!host.read(head))
        return std::nullopt;
    std::memcpy(&length, head, sizeof length);
    if (length > native_message_from_host_limit)
        return std::nullopt;
    std::string text(length, '\0');
    if (length > 0 && !host.read(std::span<std::uint8_t>(reinterpret_cast<std::uint8_t*>(text.data()), length)))
        return std::nullopt;
    if (!JsonValue::parse(text))
        return std::nullopt;
    return text;
}

// What the browser's own kind of request for a host says, for the process
// that starts it (platform/Process.h): the kind of browser, the extension
// and the host, a line each.
std::unique_ptr<platform::ChildProcess> start_host(NativeHost const& host, Loaded const& extension)
{
    return platform::ChildProcess::start_named(
        (extension.entry.flavor == Flavor::Firefox ? "firefox\n" : "chrome\n") + extension.entry.id + "\n" + host.name, &program_of_native_host);
}

// The host of that name, for the extension of that id in that kind of browser.
std::optional<NativeHost> registered_host(std::string_view name, bool firefox, std::string const& extension_id, std::string& error);

}

std::optional<platform::ProgramToStart> program_of_native_host(std::string const& asked)
{
    std::size_t const first = asked.find('\n');
    std::size_t const second = first == std::string::npos ? first : asked.find('\n', first + 1);
    if (second == std::string::npos)
        return std::nullopt;
    bool const firefox = asked.substr(0, first) == "firefox";
    std::string const id = asked.substr(first + 1, second - first - 1);
    std::string error;
    std::optional<NativeHost> const host = registered_host(asked.substr(second + 1), firefox, id, error);
    if (!host)
        return std::nullopt;
    // Each browser tells the host who is calling in its own way: Chrome the
    // extension's origin, Firefox the manifest's path and the add-on's id.
    if (firefox)
        return platform::ProgramToStart { host->program, { host->manifest, id } };
    return platform::ProgramToStart { host->program, { "chrome-extension://" + id + "/" } };
}

void set_native_host_folders(std::vector<std::string> folders)
{
    std::lock_guard const lock(folders_mutex());
    test_folders() = std::move(folders);
}

std::optional<NativeHost> find_native_host(std::string_view name, Loaded const& extension, std::string& error)
{
    return registered_host(name, extension.entry.flavor == Flavor::Firefox, extension.entry.id, error);
}

namespace {

std::optional<NativeHost> registered_host(std::string_view name, bool firefox, std::string const& extension_id, std::string& error)
{
    // (The words are the ones scripts are written against.)
    if (!host_name_ok(name)) {
        error = "Invalid native messaging host name specified.";
        return std::nullopt;
    }
    std::vector<std::filesystem::path> candidates;
    {
        std::lock_guard const lock(folders_mutex());
        if (!test_folders().empty()) {
            for (std::string const& folder : test_folders())
                candidates.push_back(std::filesystem::path(folder) / (std::string(name) + ".json"));
        }
    }
    if (candidates.empty()) {
#if defined(_WIN32)
        if (std::optional<std::string> const named = registry_manifest(firefox, name))
            candidates.emplace_back(*named);
#endif
        for (std::string const& folder : system_folders(firefox))
            candidates.push_back(std::filesystem::path(folder) / (std::string(name) + ".json"));
    }
    for (std::filesystem::path const& candidate : candidates) {
        std::optional<std::string> const text = file_text(candidate);
        std::optional<JsonValue> const manifest = text ? JsonValue::parse(*text) : std::nullopt;
        if (!manifest || !manifest->is_object())
            continue;
        JsonValue const* const named = manifest->get("name");
        JsonValue const* const path = manifest->get("path");
        JsonValue const* const type = manifest->get("type");
        if (!named || !named->is_string() || named->as_string() != name || !path || !path->is_string() || path->as_string().empty()
            || (type && type->is_string() && type->as_string() != "stdio"))
            continue;
        // Which extensions may start it: by origin for Chrome's, by id for Firefox's.
        JsonValue const* const allowed = manifest->get(firefox ? "allowed_extensions" : "allowed_origins");
        std::string const wanted = firefox ? extension_id : "chrome-extension://" + extension_id + "/";
        bool may = false;
        if (allowed && allowed->is_array()) {
            for (JsonValue const& one : allowed->as_array())
                may = may || (one.is_string() && one.as_string() == wanted);
        }
        if (!may) {
            error = "Access to the specified native messaging host is forbidden.";
            return std::nullopt;
        }
        // A path that is not whole is beside the manifest.
        std::filesystem::path program(path->as_string());
        if (program.is_relative())
            program = candidate.parent_path() / program;
        std::error_code missing;
        if (!std::filesystem::is_regular_file(program, missing)) {
            error = "Specified native messaging host not found.";
            return std::nullopt;
        }
        NativeHost host;
        host.name = std::string(name);
        host.program = program.string();
        host.manifest = candidate.string();
        return host;
    }
    error = "Specified native messaging host not found.";
    return std::nullopt;
}

}

struct NativePorts::Running {
    std::unique_ptr<platform::ChildProcess> host;
    std::thread reader;
    std::uint64_t port = 0;
    std::uint64_t context = 0;
    std::atomic<bool> closed_by_us { false };
};

NativePorts::NativePorts(Store& store)
    : m_store(store)
{
}

NativePorts::~NativePorts()
{
    std::vector<std::shared_ptr<Running>> all;
    {
        std::lock_guard const lock(m_mutex);
        for (auto& [port, running] : m_ports)
            all.push_back(running);
        m_ports.clear();
        all.insert(all.end(), m_over.begin(), m_over.end());
        m_over.clear();
    }
    for (std::shared_ptr<Running> const& one : all) {
        one->closed_by_us = true;
        one->host->end();
        if (one->reader.joinable())
            one->reader.join();
    }
}

// The threads of the hosts that have ended, joined. (Called with no lock
// held: a thread that is ending takes the lock to say so.)
void NativePorts::retire()
{
    std::vector<std::shared_ptr<Running>> over;
    {
        std::lock_guard const lock(m_mutex);
        over.swap(m_over);
    }
    for (std::shared_ptr<Running> const& one : over) {
        if (one->reader.joinable())
            one->reader.join();
    }
}

ApiAnswer NativePorts::connect(Context const& caller, Loaded const& extension, std::string_view name)
{
    retire();
    if (!extension.manifest.asks_for("nativeMessaging"))
        return failed("The extension's manifest does not ask for nativeMessaging.");
    std::string error;
    std::optional<NativeHost> const found = find_native_host(name, extension, error);
    if (!found)
        return failed(std::move(error));
    auto running = std::make_shared<Running>();
    running->host = start_host(*found, extension);
    if (!running->host)
        return failed("Failed to start native messaging host.");
    running->port = m_store.bus().new_id();
    running->context = caller.id;
    {
        std::lock_guard const lock(m_mutex);
        m_ports[running->port] = running;
    }
    // What the host says is the port's to hear, until the host ends.
    running->reader = std::thread([this, running] {
        Bus& bus = m_store.bus();
        while (std::optional<std::string> const message = next_message(*running->host))
            bus.post(running->context, "{\"type\":\"port.message\",\"port\":" + std::to_string(running->port) + ",\"message\":" + *message + "}");
        if (!running->closed_by_us) {
            bus.post(running->context, "{\"type\":\"port.disconnect\",\"port\":" + std::to_string(running->port) + ",\"error\":"
                + json_quoted("Native host has exited.") + "}");
        }
        std::lock_guard const lock(m_mutex);
        if (m_ports.erase(running->port) != 0)
            m_over.push_back(running);
    });
    ApiAnswer answer;
    answer.json = "{\"port\":" + std::to_string(running->port) + "}";
    return answer;
}

ApiAnswer NativePorts::send_once(Context const& caller, Loaded const& extension, std::string_view name, std::string_view message_json)
{
    retire();
    if (!extension.manifest.asks_for("nativeMessaging"))
        return failed("The extension's manifest does not ask for nativeMessaging.");
    if (message_json.size() > native_message_to_host_limit)
        return failed("The message is larger than a native messaging host is sent.");
    std::string error;
    std::optional<NativeHost> const found = find_native_host(name, extension, error);
    if (!found)
        return failed(std::move(error));
    auto running = std::make_shared<Running>();
    running->host = start_host(*found, extension);
    if (!running->host)
        return failed("Failed to start native messaging host.");
    running->port = m_store.bus().new_id(); // the reply's number
    running->context = caller.id;
    {
        std::lock_guard const lock(m_mutex);
        m_ports[running->port] = running;
    }
    running->reader = std::thread([this, running, message = std::string(message_json)] {
        Bus& bus = m_store.bus();
        std::string reply = "{\"type\":\"reply\",\"id\":" + std::to_string(running->port);
        std::optional<std::string> answered;
        if (running->host->write(framed(message)))
            answered = next_message(*running->host);
        reply += answered ? ",\"result\":" + *answered + "}" : ",\"error\":" + json_quoted("Native host has exited.") + "}";
        if (!running->closed_by_us)
            bus.post(running->context, reply);
        running->host->end();
        std::lock_guard const lock(m_mutex);
        if (m_ports.erase(running->port) != 0)
            m_over.push_back(running);
    });
    ApiAnswer answer;
    answer.pending = running->port;
    return answer;
}

bool NativePorts::owns(std::uint64_t port)
{
    std::lock_guard const lock(m_mutex);
    return m_ports.contains(port);
}

void NativePorts::post(std::uint64_t port, std::string_view message_json)
{
    std::shared_ptr<Running> running;
    {
        std::lock_guard const lock(m_mutex);
        auto const found = m_ports.find(port);
        if (found == m_ports.end())
            return;
        running = found->second;
    }
    if (message_json.size() > native_message_to_host_limit || !running->host->write(framed(message_json)))
        running->host->end(); // it no longer listens: the port is told when its output ends
}

void NativePorts::disconnect(std::uint64_t port)
{
    std::shared_ptr<Running> running;
    {
        std::lock_guard const lock(m_mutex);
        auto const found = m_ports.find(port);
        if (found == m_ports.end())
            return;
        running = found->second;
    }
    // Its input ends, which a host takes as the word to go; and it is made
    // to, should it not.
    running->closed_by_us = true;
    running->host->close_input();
    running->host->end();
    retire();
}

void NativePorts::left(std::uint64_t context)
{
    std::vector<std::uint64_t> gone;
    {
        std::lock_guard const lock(m_mutex);
        for (auto const& [port, running] : m_ports) {
            if (running->context == context)
                gone.push_back(port);
        }
    }
    for (std::uint64_t const port : gone)
        disconnect(port);
}

}
