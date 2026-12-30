#include "ext/Names.h"

#include "ext/Api.h"

#include "core/Json.h"
#include "net/Idna.h"
#include "net/Proxy.h"

#include <algorithm>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>

namespace sashfold::ext {

namespace {

// How many questions may be under way at once: each has a thread.
constexpr std::size_t most_questions = 16;

struct Question {
    std::uint64_t reply = 0;
    std::uint64_t context = 0;
    std::string host;
    bool canonical = false;
    bool ipv4 = true;
    bool ipv6 = true;
};

bool goes_direct(std::string const& host)
{
    std::vector<net::ProxyServer> const route = net::proxies_for(true, host, 443);
    return route.empty() || route.front().kind == net::ProxyServer::Kind::Direct;
}

std::string answer_of(Question const& question, std::optional<platform::HostAddresses> const& found)
{
    std::string list;
    for (std::string const& address : found ? found->addresses : std::vector<std::string> {}) {
        if (address.find(':') == std::string::npos ? question.ipv4 : question.ipv6)
            list += (list.empty() ? "" : ",") + json_quoted(address);
    }
    std::string const start = "{\"type\":\"reply\",\"id\":" + std::to_string(question.reply);
    if (list.empty())
        return start + ",\"error\":\"NS_ERROR_UNKNOWN_HOST\"}";
    return start + ",\"result\":{\"addresses\":[" + list + "]"
        + (question.canonical ? ",\"canonicalName\":" + json_quoted(found->canonical_name.empty() ? question.host : found->canonical_name) : std::string())
        + ",\"isTRR\":false}}";
}

}

struct Names::Shared {
    std::mutex mutex;
    Bus* bus = nullptr; // null once whoever it belonged to is gone
    Look look;
    std::vector<Question> queue;
    std::size_t running = 0;
};

Names::Names(Bus& bus)
    : m_shared(std::make_shared<Shared>())
{
    m_shared->bus = &bus;
    m_shared->look = [](std::string const& host) { return platform::addresses_of(host); };
}

Names::~Names()
{
    std::lock_guard<std::mutex> const lock(m_shared->mutex);
    m_shared->bus = nullptr;
    m_shared->queue.clear();
}

void Names::set_look(Look look)
{
    std::lock_guard<std::mutex> const lock(m_shared->mutex);
    m_shared->look = std::move(look);
}

ApiAnswer Names::resolve(Context const& caller, JsonValue const& args)
{
    Question question;
    question.context = caller.id;
    if (JsonValue const* const host = args.get("hostname"); host && host->is_string())
        question.host = net::domain_to_ascii(host->as_string()).value_or(std::string());
    if (JsonValue const* const flags = args.get("flags"); flags && flags->is_array()) {
        auto const has = [&](std::string_view name) {
            return std::any_of(flags->as_array().begin(), flags->as_array().end(), [&](JsonValue const& one) { return one.is_string() && one.as_string() == name; });
        };
        question.canonical = has("canonical_name");
        question.ipv4 = !has("disable_ipv4");
        question.ipv6 = !has("disable_ipv6");
    }
    ApiAnswer answer;
    if (question.host.empty()) {
        answer.error = "NS_ERROR_UNKNOWN_HOST";
        return answer;
    }
    std::lock_guard<std::mutex> const lock(m_shared->mutex);
    question.reply = m_shared->bus->new_id();
    answer.pending = question.reply;
    m_shared->queue.push_back(std::move(question));
    if (m_shared->running >= most_questions)
        return answer;
    ++m_shared->running;
    // (Not waited for by anyone: the resolver cannot be told to stop, and
    // may take half a minute over a network that does not answer.)
    std::thread([shared = m_shared] {
        std::unique_lock<std::mutex> hold(shared->mutex);
        while (!shared->queue.empty()) {
            Question const asked = std::move(shared->queue.front());
            shared->queue.erase(shared->queue.begin());
            Look const look = shared->look;
            hold.unlock();
            std::optional<platform::HostAddresses> const found = goes_direct(asked.host) ? look(asked.host) : std::nullopt;
            hold.lock();
            if (shared->bus)
                shared->bus->post(asked.context, answer_of(asked, found));
        }
        --shared->running;
    }).detach();
    return answer;
}

}
