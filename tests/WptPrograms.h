#pragma once

// The server programs of the web-platform-tests checkout (its .py files), run
// for the scripted test runner by tools/wpt-handlers.py: a program beside this
// one that calls them with the suite's own request and response classes. One is
// started for each thread that runs tests, when a test first needs it.

#include "core/Json.h"
#include "net/Http.h"
#include "platform/Process.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace sashfold::test {

// What a program answered. The times are what it slept, in seconds: before
// its headers, and before its last byte.
struct ProgramAnswer {
    int status = 0; // 0: the connection ended without a response
    std::string reason;
    std::vector<net::Header> headers;
    std::vector<std::uint8_t> body;
    double delay = 0;
    double body_delay = 0;
    bool endless = false; // it was still at it when it was given up
};

class WptPrograms {
public:
    // The one of this thread, over the checkout at `root`.
    static WptPrograms& of_this_thread(std::filesystem::path const& root)
    {
        thread_local WptPrograms programs(root);
        return programs;
    }

    // Nothing when the programs cannot be run here.
    std::optional<ProgramAnswer> ask(std::string const& method, std::string const& url, std::vector<net::Header> const& headers,
        std::vector<std::uint8_t> const& body, std::string const& partition)
    {
        if (!m_started) {
            m_started = true;
#if defined(_WIN32)
            (void)m_root;
#else
            std::filesystem::path const script = m_root.parent_path() / "tools" / "wpt-handlers.py";
            if (std::filesystem::exists(script))
                m_child = platform::ChildProcess::start("/usr/bin/env", { "python3", script.string(), m_root.string() });
#endif
        }
        if (!m_child)
            return std::nullopt;
        std::string asked = "{\"method\":" + quoted(method) + ",\"url\":" + quoted(url) + ",\"partition\":" + quoted(partition) + ",\"headers\":[";
        for (std::size_t i = 0; i < headers.size(); ++i)
            asked += std::string(i ? "," : "") + "[" + quoted(headers[i].name) + "," + quoted(headers[i].value) + "]";
        asked += "]}";
        std::vector<std::uint8_t> head;
        std::vector<std::uint8_t> content;
        if (!send(std::vector<std::uint8_t>(asked.begin(), asked.end())) || !send(body) || !receive(head) || !receive(content)) {
            m_child.reset();
            return std::nullopt;
        }
        std::optional<JsonValue> const said = JsonValue::parse(std::string_view(reinterpret_cast<char const*>(head.data()), head.size()));
        if (!said)
            return std::nullopt;
        ProgramAnswer answer;
        auto const number = [&](std::string_view key) {
            JsonValue const* const value = said->get(key);
            return value && value->is_number() ? value->as_number() : 0.0;
        };
        answer.status = static_cast<int>(number("status"));
        answer.delay = number("delay");
        answer.body_delay = answer.delay;
        if (JsonValue const* const reason = said->get("reason"); reason && reason->is_string())
            answer.reason = reason->as_string();
        if (JsonValue const* const endless = said->get("endless"); endless && endless->is_bool())
            answer.endless = endless->as_bool();
        if (JsonValue const* const list = said->get("headers"); list && list->is_array()) {
            for (JsonValue const& pair : list->as_array()) {
                if (pair.is_array() && pair.as_array().size() == 2)
                    answer.headers.push_back({ pair.as_array()[0].as_string(), pair.as_array()[1].as_string() });
            }
        }
        if (JsonValue const* const chunks = said->get("chunks"); chunks && chunks->is_array() && !chunks->as_array().empty())
            answer.body_delay = chunks->as_array().back().as_array()[0].as_number();
        answer.body = std::move(content);
        return answer;
    }

private:
    explicit WptPrograms(std::filesystem::path root)
        : m_root(std::filesystem::absolute(root))
    {
    }

    // (Headers are bytes: each is written as the code point of its number.)
    static std::string quoted(std::string const& text)
    {
        static constexpr char hex[] = "0123456789abcdef";
        std::string out = "\"";
        for (char const c : text) {
            auto const byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte >= 0x7F || c == '"' || c == '\\') {
                out += "\\u00";
                out += hex[byte >> 4];
                out += hex[byte & 15];
            } else {
                out += c;
            }
        }
        return out + "\"";
    }

    bool send(std::vector<std::uint8_t> const& bytes)
    {
        auto const length = static_cast<std::uint32_t>(bytes.size());
        std::vector<std::uint8_t> whole { static_cast<std::uint8_t>(length), static_cast<std::uint8_t>(length >> 8),
            static_cast<std::uint8_t>(length >> 16), static_cast<std::uint8_t>(length >> 24) };
        whole.insert(whole.end(), bytes.begin(), bytes.end());
        return m_child->write(whole);
    }

    bool receive(std::vector<std::uint8_t>& into)
    {
        std::uint8_t length[4];
        if (!m_child->read(length))
            return false;
        into.resize(length[0] | std::size_t { length[1] } << 8 | std::size_t { length[2] } << 16 | std::size_t { length[3] } << 24);
        return into.empty() || m_child->read(into);
    }

    std::filesystem::path m_root;
    std::unique_ptr<platform::ChildProcess> m_child;
    bool m_started = false;
};

}
