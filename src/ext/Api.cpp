#include "ext/Api.h"

#include "core/Json.h"
#include "ext/Storage.h"
#include "net/Url.h"

#include <cstdio>

namespace sashfold::ext {

namespace {

std::string json_string(std::string_view text)
{
    return json_quoted(text);
}

ApiAnswer failed(std::string words)
{
    ApiAnswer answer;
    answer.error = std::move(words);
    return answer;
}

// "keys": null for all of them, else a list of names.
std::optional<std::vector<std::string>> keys_of(JsonValue const& args)
{
    JsonValue const* const keys = args.get("keys");
    if (!keys || !keys->is_array())
        return std::nullopt;
    std::vector<std::string> out;
    for (JsonValue const& key : keys->as_array()) {
        if (key.is_string())
            out.push_back(key.as_string());
    }
    return out;
}

// What a change replaced, as { "key": "<the old value's JSON>" | null }.
std::string replaced_json(Storage::Replaced const& replaced)
{
    std::string out = "{";
    for (auto const& [key, old] : replaced) {
        if (out.size() > 1)
            out += ",";
        out += json_string(key) + ":" + (old ? json_string(*old) : std::string("null"));
    }
    return out + "}";
}

// The changes to an area, told to every part of the extension: each key
// with the JSON its value had and has, null for none.
void tell_of_changes(Bus& bus, std::string_view extension, std::string_view area, Storage::Replaced const& replaced,
    std::vector<std::pair<std::string, std::string>> const* stored)
{
    std::string changes;
    for (auto const& [key, old] : replaced) {
        std::optional<std::string> now;
        if (stored) {
            for (auto const& [stored_key, value] : *stored) {
                if (stored_key == key)
                    now = value;
            }
        }
        if (old == now)
            continue;
        if (!changes.empty())
            changes += ",";
        changes += json_string(key) + ":{\"old\":" + (old ? json_string(*old) : std::string("null")) + ",\"new\":"
            + (now ? json_string(*now) : std::string("null")) + "}";
    }
    if (changes.empty())
        return;
    bus.post_all(extension, "{\"type\":\"storage\",\"area\":" + json_string(area) + ",\"changes\":{" + changes + "}}");
}

ApiAnswer storage_call(Storage& storage, Bus& bus, std::string_view extension, std::string_view verb, JsonValue const& args)
{
    JsonValue const* const named = args.get("area");
    std::string const area = named && named->is_string() ? named->as_string() : std::string();
    if (!Storage::known_area(area))
        return failed("There is no such storage area.");
    std::optional<std::vector<std::string>> const keys = keys_of(args);
    ApiAnswer answer;
    if (verb == "get") {
        std::string out = "{";
        for (auto const& [key, value] : storage.get(area, keys ? &*keys : nullptr)) {
            if (out.size() > 1)
                out += ",";
            out += json_string(key) + ":" + json_string(value);
        }
        answer.json = out + "}";
    } else if (verb == "set") {
        std::vector<std::pair<std::string, std::string>> items;
        if (JsonValue const* const list = args.get("items"); list && list->is_array()) {
            for (JsonValue const& item : list->as_array()) {
                if (item.is_array() && item.as_array().size() == 2 && item.as_array()[0].is_string() && item.as_array()[1].is_string())
                    items.emplace_back(item.as_array()[0].as_string(), item.as_array()[1].as_string());
            }
        }
        Storage::Replaced replaced;
        std::string error;
        if (!storage.set(area, items, replaced, error))
            return failed(std::move(error));
        answer.json = replaced_json(replaced);
        tell_of_changes(bus, extension, area, replaced, &items);
    } else if (verb == "remove") {
        Storage::Replaced const replaced = storage.remove(area, keys ? *keys : std::vector<std::string> {});
        answer.json = replaced_json(replaced);
        tell_of_changes(bus, extension, area, replaced, nullptr);
    } else if (verb == "clear") {
        Storage::Replaced const replaced = storage.clear(area);
        answer.json = replaced_json(replaced);
        tell_of_changes(bus, extension, area, replaced, nullptr);
    } else if (verb == "bytes") {
        answer.json = std::to_string(storage.bytes_in_use(area, keys ? &*keys : nullptr));
    } else {
        return failed("storage." + std::string(verb) + " is not supported yet.");
    }
    return answer;
}

std::uint64_t number_of(JsonValue const& args, std::string_view key)
{
    JsonValue const* const value = args.get(key);
    return value && value->is_number() && value->as_number() > 0 ? static_cast<std::uint64_t>(value->as_number()) : 0;
}

std::string text_of(JsonValue const& args, std::string_view key)
{
    JsonValue const* const value = args.get(key);
    return value && value->is_string() ? value->as_string() : std::string();
}

// The parts of the extension a message from `caller` to "the extension"
// reaches: its background and its pages, never its scripts in pages of the
// web, and never the caller itself.
std::vector<std::uint64_t> extension_side(Bus const& bus, Context const& caller)
{
    std::vector<std::uint64_t> out;
    for (Context const& other : bus.contexts(caller.extension)) {
        if (other.id != caller.id && other.kind != ContextKind::Content)
            out.push_back(other.id);
    }
    return out;
}

ApiAnswer messaging_call(Bus& bus, Context const& caller, std::string_view method, JsonValue const& args)
{
    ApiAnswer answer;
    if (method == "runtime.sendMessage") {
        answer.pending = bus.send_message(caller.id, extension_side(bus, caller), text_of(args, "message"), sender_json(caller));
        if (answer.pending == 0)
            return failed("Could not establish connection. Receiving end does not exist.");
    } else if (method == "runtime.respond") {
        bus.respond(number_of(args, "request"), caller.id, text_of(args, "response"));
    } else if (method == "runtime.decline") {
        std::uint64_t const how = number_of(args, "how");
        bus.decline(number_of(args, "request"), caller.id, how == 2 ? Declined::Later : how == 1 ? Declined::NoAnswer : Declined::NoListener);
    } else if (method == "runtime.connect") {
        std::uint64_t const port = bus.open_port(caller.id, extension_side(bus, caller), json_string(text_of(args, "name")), sender_json(caller));
        // With no one to connect to the port is still handed out, and
        // closes at once with the error, as in both browsers.
        std::uint64_t const number = port != 0 ? port : bus.new_id();
        if (port == 0) {
            bus.post(caller.id, "{\"type\":\"port.disconnect\",\"port\":" + std::to_string(number) + ",\"error\":"
                + json_string("Could not establish connection. Receiving end does not exist.") + "}");
        }
        answer.json = "{\"port\":" + std::to_string(number) + "}";
    } else if (method == "tabs.sendMessage" || method == "tabs.connect") {
        // To the extension's scripts in that tab's page: every frame's, or
        // the one frame's that is named.
        std::uint64_t const tab = number_of(args, "tab");
        JsonValue const* const named = args.get("frame");
        std::optional<std::uint64_t> const frame = named && named->is_number() && named->as_number() >= 0
            ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(named->as_number()))
            : std::nullopt;
        std::vector<std::uint64_t> to;
        for (Context const& other : bus.contexts(caller.extension)) {
            if (other.kind == ContextKind::Content && other.tab == tab && tab != 0 && (!frame || other.frame == *frame))
                to.push_back(other.id);
        }
        if (method == "tabs.sendMessage") {
            answer.pending = bus.send_message(caller.id, to, text_of(args, "message"), sender_json(caller));
            if (answer.pending == 0)
                return failed("Could not establish connection. Receiving end does not exist.");
        } else {
            std::uint64_t const port = bus.open_port(caller.id, to, json_string(text_of(args, "name")), sender_json(caller));
            std::uint64_t const number = port != 0 ? port : bus.new_id();
            if (port == 0) {
                bus.post(caller.id, "{\"type\":\"port.disconnect\",\"port\":" + std::to_string(number) + ",\"error\":"
                    + json_string("Could not establish connection. Receiving end does not exist.") + "}");
            }
            answer.json = "{\"port\":" + std::to_string(number) + "}";
        }
    } else if (method == "scripting.done") {
        // What a script sent into a page came to, handed to the part of
        // the same extension that asked for it.
        std::uint64_t const to = number_of(args, "to");
        std::optional<Context> const asker = bus.context(to);
        if (caller.kind == ContextKind::Content && asker && asker->extension == caller.extension) {
            std::string event = "{\"type\":\"reply\",\"id\":" + std::to_string(number_of(args, "reply"));
            if (JsonValue const* const error = args.get("error"); error && error->is_string())
                event += ",\"error\":" + json_string(error->as_string());
            else if (std::string const result = text_of(args, "result"); !result.empty())
                event += ",\"result\":" + result;
            bus.post(to, event + "}");
        }
    } else if (method == "port.accept") {
        bus.accept_port(number_of(args, "port"), caller.id);
    } else if (method == "port.decline") {
        bus.decline_port(number_of(args, "port"), caller.id);
    } else if (method == "port.post") {
        bus.port_post(number_of(args, "port"), caller.id, text_of(args, "message"));
    } else if (method == "port.disconnect") {
        bus.port_disconnect(number_of(args, "port"), caller.id);
    } else {
        return failed(std::string(method) + " is not supported yet.");
    }
    return answer;
}

}

bool is_shell_method(std::string_view method)
{
    if (method == "tabs.sendMessage" || method == "tabs.connect")
        return false; // to the extension's scripts in a tab: the bus's
    if (method == "scripting.done")
        return false; // a script in a page handing back what it was sent to run: the bus's
    return method.starts_with("tabs.") || method.starts_with("windows.") || method.starts_with("action.") || method.starts_with("scripting.");
}

std::string sender_json(Context const& context)
{
    std::string out = "{\"id\":" + json_string(context.extension);
    if (!context.url.empty()) {
        out += ",\"url\":" + json_string(context.url);
        if (std::optional<net::Url> const url = net::parse_url(context.url))
            out += ",\"origin\":" + json_string(url->serialize_origin());
    }
    if (context.kind != ContextKind::Background && context.tab != 0) {
        out += ",\"tab\":{\"id\":" + std::to_string(context.tab) + ",\"url\":" + json_string(context.url)
            + ",\"incognito\":" + (context.private_tab ? "true" : "false") + "}";
        out += ",\"frameId\":" + std::to_string(context.frame);
    }
    return out + "}";
}

ApiAnswer answer_call(Store& store, std::uint64_t caller_id, std::string_view method, std::string_view args_json)
{
    Bus& bus = store.bus();
    std::optional<Context> const caller = bus.context(caller_id);
    if (!caller)
        return failed("The extension is no longer running here.");
    std::optional<Installed> const entry = store.find(caller->extension);
    if (!entry || !entry->enabled)
        return failed("The extension is no longer installed.");
    std::optional<JsonValue> const args = JsonValue::parse(args_json);
    if (!args || !args->is_object())
        return failed("The call's arguments could not be read.");
    if (method.starts_with("storage.")) {
        std::shared_ptr<Storage> const storage = store.storage(caller->extension);
        if (!storage)
            return failed("There is nowhere to keep this extension's storage.");
        return storage_call(*storage, bus, caller->extension, method.substr(8), *args);
    }
    if (method.starts_with("port.") || method == "runtime.sendMessage" || method == "runtime.respond" || method == "runtime.decline"
        || method == "runtime.connect" || method == "tabs.sendMessage" || method == "tabs.connect" || method == "scripting.done")
        return messaging_call(bus, *caller, method, *args);
    if (method.starts_with("declarativeNetRequest."))
        return store.requests().rules_call(*caller, method.substr(22), *args);
    if (method.starts_with("webRequest."))
        return store.requests().listeners_call(*caller, method.substr(11), *args);
    if (method == "runtime.getPlatformInfo") {
        ApiAnswer answer;
#if defined(_WIN32)
        std::string const os = "win";
#elif defined(__APPLE__)
        std::string const os = "mac";
#else
        std::string const os = "linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
        std::string const arch = "arm64";
#else
        std::string const arch = "x86-64";
#endif
        answer.json = "{\"os\":\"" + os + "\",\"arch\":\"" + arch + "\",\"nacl_arch\":\"" + arch + "\"}";
        return answer;
    }
    return failed(std::string(method) + " is not supported yet.");
}

}
