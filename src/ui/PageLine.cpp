#include "ui/PageLine.h"

#include "core/TraceClock.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <utility>

namespace sashfold::ui::line {

namespace {

// At the end of a message, so that what it carries is the front of it.
constexpr std::size_t envelope = 1 + 8 + 8;

void put(std::vector<std::uint8_t>& bytes, std::uint64_t value)
{
    for (int i = 0; i < 8; ++i)
        bytes.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

std::uint64_t got(std::uint8_t const* at)
{
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(at[i]) << (8 * i);
    return value;
}

// SASHFOLD_LINE_TRACE=<file>: a line for every message, at the window's end.
// Which pipe, whether it came or went, the word, the question's number, what
// it is of, and its bytes and files. (A page's process may open no file, and
// writes none.)
void trace(void const* line, char way, std::uint8_t word, std::uint64_t number, std::uint64_t of, std::size_t bytes, std::size_t files)
{
    static std::FILE* const out = [] {
        char const* const path = std::getenv("SASHFOLD_LINE_TRACE");
        return path && *path ? std::fopen(path, "ae") : nullptr;
    }();
    if (out) {
        std::fprintf(out, "%.6f %p %c %u %llu %llu %zu %zu\n", trace_seconds(), line, way, static_cast<unsigned>(word), static_cast<unsigned long long>(number),
            static_cast<unsigned long long>(of), bytes, files);
        std::fflush(out);
    }
}

}

Line::Line(std::shared_ptr<platform::MessagePipe> pipe)
    : m_pipe(std::move(pipe))
{
}

Line::Line(platform::Descriptor end)
    : Line(std::make_shared<platform::MessagePipe>(std::move(end)))
{
}

Line::~Line() { end(); }

bool Line::send(Word word, std::uint64_t number, std::uint64_t of, std::span<std::uint8_t const> bytes, std::span<int const> files)
{
    if (files.size() > most_files)
        return false;
    std::vector<std::uint8_t> message;
    message.reserve(bytes.size() + envelope);
    message.assign(bytes.begin(), bytes.end());
    message.push_back(static_cast<std::uint8_t>(word));
    put(message, number);
    put(message, of);

    std::lock_guard<std::mutex> const lock(m_sending);
    trace(this, '>', static_cast<std::uint8_t>(word), number, of, bytes.size(), files.size());
    std::vector<std::uint8_t> ahead;
    while (files.size() > platform::MessagePipe::most_files) {
        ahead.assign(1, static_cast<std::uint8_t>(Word::Files));
        put(ahead, 0);
        put(ahead, 0);
        if (!m_pipe->send(ahead, files.first(platform::MessagePipe::most_files)))
            return false;
        files = files.subspan(platform::MessagePipe::most_files);
    }
    return m_pipe->send(message, files);
}

bool Line::say(Word word, std::uint64_t of, std::span<std::uint8_t const> bytes, std::span<int const> files)
{
    return send(word, 0, of, bytes, files);
}

bool Line::answer(std::uint64_t number, std::span<std::uint8_t const> bytes, std::span<int const> files)
{
    return send(Word::Answer, number, 0, bytes, files);
}

Line::Answered Line::ask(Word word, std::uint64_t of, std::span<std::uint8_t const> bytes, std::function<bool()> const& given_up)
{
    Waiting mine;
    std::uint64_t number = 0;
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_over)
            return {};
        number = ++m_last;
        m_waiting.emplace(number, &mine);
    }
    bool const sent = send(word, number, of, bytes, {});
    std::unique_lock<std::mutex> lock(m_mutex);
    while (sent && !mine.came && !m_over) {
        if (!given_up) {
            m_answered.wait(lock);
            continue;
        }
        m_answered.wait_for(lock, std::chrono::milliseconds(20));
        if (!mine.came && given_up())
            break;
    }
    m_waiting.erase(number);
    return std::move(mine.answer);
}

std::optional<Message> Line::next()
{
    for (;;) {
        std::optional<platform::MessagePipe::Message> heard = m_pipe->receive();
        if (!heard || heard->bytes.size() < envelope) {
            over();
            return std::nullopt;
        }
        std::uint8_t const* const at = heard->bytes.data() + (heard->bytes.size() - envelope);
        Message message;
        if (at[0] > static_cast<std::uint8_t>(Word::Last) || m_files.size() + heard->files.size() > most_files) {
            over();
            return std::nullopt;
        }
        std::uint8_t const at_word = at[0];
        message.word = static_cast<Word>(at_word);
        message.number = got(at + 1);
        message.of = got(at + 9);
        if (message.word == Word::Files) {
            std::ranges::move(heard->files, std::back_inserter(m_files));
            continue;
        }
        if (m_files.empty()) {
            message.files = std::move(heard->files);
        } else {
            message.files = std::exchange(m_files, {});
            std::ranges::move(heard->files, std::back_inserter(message.files));
        }
        message.bytes = std::move(heard->bytes);
        message.bytes.resize(message.bytes.size() - envelope);
        trace(this, '<', at_word, message.number, message.of, message.bytes.size(), message.files.size());
        if (message.word != Word::Answer)
            return message;
        {
            // (One that nobody waits for any more is let go.)
            std::lock_guard<std::mutex> const lock(m_mutex);
            auto const found = m_waiting.find(message.number);
            if (found == m_waiting.end() || found->second->came)
                continue;
            found->second->answer = { true, std::move(message.bytes), std::move(message.files) };
            found->second->came = true;
        }
        m_answered.notify_all();
    }
}

void Line::over()
{
    m_pipe->end();
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_over = true;
    }
    m_answered.notify_all();
}

void Line::end() { over(); }

Strands::Strands(std::size_t threads)
    : m_most(std::max<std::size_t>(threads, 1))
{
}

Strands::~Strands()
{
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        m_over = true;
    }
    m_changed.notify_all();
    for (std::thread& one : m_threads)
        one.join();
}

void Strands::submit(std::uint64_t of, std::function<void()> work)
{
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_over)
            return;
        // (An entry with nothing in it is one whose last piece runs now.)
        auto const [its, made] = m_work.try_emplace(of);
        its->second.push_back(std::move(work));
        if (!made)
            return;
        m_ready.push_back(of);
        if (m_idle < m_ready.size() && m_threads.size() < m_most)
            m_threads.emplace_back([this] { run(); });
    }
    m_changed.notify_one();
}

void Strands::run()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    for (;;) {
        ++m_idle;
        m_changed.wait(lock, [this] { return m_over || !m_ready.empty(); });
        --m_idle;
        if (m_over)
            return;
        std::uint64_t const of = m_ready.front();
        m_ready.pop_front();
        auto const its = m_work.find(of);
        std::function<void()> work = std::move(its->second.front());
        its->second.pop_front();
        lock.unlock();
        work();
        work = nullptr;
        lock.lock();
        if (its->second.empty()) {
            m_work.erase(its);
        } else {
            m_ready.push_back(of);
            m_changed.notify_one();
        }
    }
}

}
