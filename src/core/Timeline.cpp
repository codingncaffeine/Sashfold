#include "core/Timeline.h"

#include "core/TraceClock.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace sashfold {

namespace {

struct Kept {
    std::mutex mutex;
    std::FILE* file = nullptr;
    std::atomic<bool> on = false;

    Kept()
    {
        if (char const* const asked = std::getenv("SASHFOLD_EXT_TIMELINE"); asked && *asked)
            open(asked);
    }
    void open(std::string const& path)
    {
        if (file && file != stderr)
            std::fclose(file);
        file = path.empty() ? nullptr : path == "-" ? stderr : std::fopen(path.c_str(), "wb");
        on = file != nullptr;
    }
};

// Never taken down: a thread may still write as the program ends.
Kept& kept()
{
    static Kept* const one = new Kept;
    return *one;
}

}

bool timeline_on()
{
    return kept().on.load(std::memory_order_relaxed);
}

void timeline(std::string_view who, std::string_view what)
{
    Kept& to = kept();
    std::lock_guard const lock(to.mutex);
    if (!to.file)
        return;
    std::string line = trace_stamp();
    line += who;
    line += " | ";
    for (char const c : what)
        line += c == '\n' || c == '\r' ? ' ' : c;
    line += '\n';
    std::fwrite(line.data(), 1, line.size(), to.file);
    // (A run that is ended from outside keeps what it said.)
    std::fflush(to.file);
}

std::string timeline_text(std::string_view text, std::size_t most)
{
    std::string out;
    std::size_t end = text.size();
    if (end > most) {
        end = most;
        while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80)
            --end;
    }
    for (char const c : text.substr(0, end))
        out += c == '\n' || c == '\r' ? ' ' : c;
    if (end < text.size())
        out += "... (" + std::to_string(text.size()) + " bytes)";
    return out;
}

void timeline_to(std::string const& path)
{
    Kept& to = kept();
    std::lock_guard const lock(to.mutex);
    to.open(path);
}

}
