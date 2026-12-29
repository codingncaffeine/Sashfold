#include "ext/Api.h"

#include "core/Json.h"
#include "ext/Storage.h"

#include <cstdio>

namespace sashfold::ext {

namespace {

std::string json_string(std::string_view text)
{
    std::string out = "\"";
    for (unsigned char const c : text) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (c < 0x20) {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
                out += buffer;
            } else {
                out.push_back(static_cast<char>(c));
            }
        }
    }
    out.push_back('"');
    return out;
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

ApiAnswer storage_call(Storage& storage, std::string_view verb, JsonValue const& args)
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
    } else if (verb == "remove") {
        answer.json = replaced_json(storage.remove(area, keys ? *keys : std::vector<std::string> {}));
    } else if (verb == "clear") {
        answer.json = replaced_json(storage.clear(area));
    } else if (verb == "bytes") {
        answer.json = std::to_string(storage.bytes_in_use(area, keys ? &*keys : nullptr));
    } else {
        return failed("storage." + std::string(verb) + " is not supported yet.");
    }
    return answer;
}

}

ApiAnswer answer_call(Store& store, std::string_view id, std::string_view method, std::string_view args_json)
{
    std::optional<Installed> const entry = store.find(id);
    if (!entry || !entry->enabled)
        return failed("The extension is no longer installed.");
    std::optional<JsonValue> const args = JsonValue::parse(args_json);
    if (!args || !args->is_object())
        return failed("The call's arguments could not be read.");
    if (method.starts_with("storage.")) {
        std::shared_ptr<Storage> const storage = store.storage(id);
        if (!storage)
            return failed("There is nowhere to keep this extension's storage.");
        return storage_call(*storage, method.substr(8), *args);
    }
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
