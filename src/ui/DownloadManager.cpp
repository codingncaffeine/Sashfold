#include "ui/DownloadManager.h"


#include "net/RequestOwner.h"
#include "net/Stopper.h"
#include "ui/Downloads.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <tuple>
#include <utility>

namespace sashfold::ui {

namespace {

using Clock = std::chrono::steady_clock;

// What the reader, or the manager's end, asked of a download on its way.
enum class Stop { None, Pause, Wait, Cancel, Shutdown };

constexpr int longest_wait_ms = 60000; // between two tries

// How one asking for a download's bytes ended.
enum class Outcome {
    None, // not asked yet
    Done, // the file is whole
    Paused,
    Waiting, // its turn has not come
    Canceled,
    Shutdown, // the manager is going: left as it is
    Lost, // the connection, or the server for a moment: worth another try
    Refused, // not to be had by asking again
};

std::string lowered(std::string_view text)
{
    std::string out(text);
    for (char& c : out)
        c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    return out;
}

std::string_view trimmed(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t'))
        text.remove_suffix(1);
    return text;
}

std::optional<std::uint64_t> number_of(std::string_view text)
{
    text = trimmed(text);
    if (text.empty() || text.size() > 18)
        return std::nullopt;
    std::uint64_t value = 0;
    for (char const c : text) {
        if (c < '0' || c > '9')
            return std::nullopt;
        value = value * 10 + static_cast<std::uint64_t>(c - '0');
    }
    return value;
}

// Content-Range: "bytes 100-999/1000", or with "*" where the whole is not known.
struct ContentRange {
    std::uint64_t first = 0;
    std::uint64_t total = 0; // 0: not said
};
std::optional<ContentRange> content_range_of(std::string_view value)
{
    value = trimmed(value);
    if (lowered(value.substr(0, 5)) != "bytes")
        return std::nullopt;
    value = trimmed(value.substr(5));
    std::size_t const dash = value.find('-');
    std::size_t const slash = value.find('/');
    if (dash == std::string_view::npos || slash == std::string_view::npos || slash < dash)
        return std::nullopt;
    std::optional<std::uint64_t> const first = number_of(value.substr(0, dash));
    if (!first)
        return std::nullopt;
    ContentRange range;
    range.first = *first;
    if (std::optional<std::uint64_t> const total = number_of(value.substr(slash + 1)))
        range.total = *total;
    return range;
}

std::uint64_t size_of_file(std::string const& path)
{
    std::error_code error;
    std::uintmax_t const size = std::filesystem::file_size(path, error);
    return error ? 0 : static_cast<std::uint64_t>(size);
}

void delete_file(std::string const& path)
{
    if (path.empty())
        return;
    std::error_code error;
    std::filesystem::remove(path, error);
}

// A file given another path, over whatever stands there: renamed, or — to
// another disk — copied and the first deleted.
bool move_file(std::string const& from, std::string const& to, std::string& why_not)
{
    std::error_code failed;
    std::filesystem::rename(from, to, failed);
    if (!failed)
        return true;
    std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing, failed);
    if (failed) {
        why_not = failed.message();
        return false;
    }
    std::filesystem::remove(from, failed);
    return true;
}

// A download on its way, or waiting to be tried again.
struct Active {
    std::uint64_t id = 0;
    std::atomic<Stop> stop { Stop::None };
    std::atomic<bool> again { false }; // asked to go on while it was still being paused
    std::atomic<std::uint64_t> received { 0 };
    mutable std::mutex mutex;
    std::string partial; // the file it is written to, once it has one
    std::deque<std::pair<Clock::time_point, std::uint64_t>> samples; // when, and how much had arrived
};

}

struct DownloadManager::State : std::enable_shared_from_this<State> {
    std::shared_ptr<DownloadList> list;
    mutable std::mutex mutex;
    mutable std::condition_variable idle;
    Fetch fetch;
    std::string directory;
    std::function<std::int64_t()> clock;
    // Told under a lock of its own: once the manager has let go of it, no
    // thread is still inside it.
    mutable std::mutex wake_mutex;
    std::function<void()> wake;
    int retries = 3;
    int first_wait_ms = 1000;
    int at_once = 0;
    int looking = 0; // threads that look for files
    int handing_on = 0; // downloads that have ended and are giving the next its turn: not idle yet
    // Held while it is decided whose turn it is, so that two that end at the
    // same moment do not begin the same one, or one too many.
    std::mutex turns;
    std::map<std::uint64_t, std::shared_ptr<Active>> active;
    struct Worker {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> finished;
    };
    std::vector<Worker> workers;
    bool closing = false;
    // Held while a file that is whole is given its place, and while the
    // reader's choice of that place is taken: one of the two sees the other.
    std::mutex placing;

    std::int64_t now() const
    {
        std::function<std::int64_t()> told;
        {
            std::lock_guard<std::mutex> const lock(mutex);
            told = clock;
        }
        if (told)
            return told();
        return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    void changed() const
    {
        std::lock_guard<std::mutex> const lock(wake_mutex);
        if (wake)
            wake();
    }

    std::string folder() const
    {
        std::lock_guard<std::mutex> const lock(mutex);
        return directory;
    }

    std::shared_ptr<Active> enlist(std::uint64_t id)
    {
        auto active_one = std::make_shared<Active>();
        active_one->id = id;
        std::lock_guard<std::mutex> const lock(mutex);
        if (closing)
            return nullptr;
        active[id] = active_one;
        return active_one;
    }

    // A thread of the manager's for a download: what work() does.
    void launch(std::shared_ptr<Active> const& one, int lost, Outcome last, std::string error)
    {
        std::lock_guard<std::mutex> const lock(mutex);
        if (closing) {
            active.erase(one->id);
            idle.notify_all();
            return;
        }
        std::shared_ptr<State> const self = shared_from_this();
        run([self, one, lost, last, error = std::move(error)] { self->work(one, lost, last, error); });
    }

    // A thread of the manager's. (The lock is the caller's.)
    void run(std::function<void()> task)
    {
        // The threads that are done are let go of.
        for (auto it = workers.begin(); it != workers.end();) {
            if (it->finished->load()) {
                it->thread.join();
                it = workers.erase(it);
            } else {
                ++it;
            }
        }
        auto finished = std::make_shared<std::atomic<bool>>(false);
        workers.push_back(Worker { std::thread([task = std::move(task), finished] {
                                       task();
                                       finished->store(true);
                                   }),
            finished });
    }

    // Whether another may begin now, or go on (`mine` counts itself).
    bool has_room(bool mine = false) const
    {
        std::lock_guard<std::mutex> const lock(mutex);
        return at_once == 0 || active.size() < static_cast<std::size_t>(at_once) + (mine ? 1 : 0);
    }

    std::pair<Outcome, std::string> ask(std::shared_ptr<Active> const& one);
    void work(std::shared_ptr<Active> const& one, int lost, Outcome last, std::string error);
    void conclude(std::shared_ptr<Active> const& one, Outcome outcome, std::string const& error);
    void retire(std::shared_ptr<Active> const& one);
    bool resume(std::uint64_t id, bool now);
    bool begin(std::uint64_t id);
    void next_turns();
};

namespace {

// The file a download is written to as it arrives.
class FileSink final : public net::BodySink {
public:
    using State = DownloadManager::State;

    // For a download that is listed: `offset` is how much of it its file
    // holds, which the request asked to go on from.
    FileSink(std::shared_ptr<State> state, std::shared_ptr<Active> active, std::uint64_t offset)
        : m_state(std::move(state))
        , m_active(std::move(active))
        , m_offset(offset)
    {
    }
    // For a navigation, which is listed when it turns out to be a download.
    FileSink(std::shared_ptr<State> state, std::string referrer, std::string container, std::function<void(std::uint64_t)> taken)
        : m_state(std::move(state))
        , m_navigation(true)
        , m_referrer(std::move(referrer))
        , m_container(std::move(container))
        , m_taken(std::move(taken))
    {
    }

    void request(net::Url const& url) override
    {
        m_url = url;
        // (Asked here, on the fetch's own thread: what comes over a shared
        // connection is handed over on that connection's.)
        m_stop = net::current_request_owner().stop;
    }

    bool accepts(int status, std::vector<net::Header> const& headers) override
    {
        // Written as it comes off the wire, so only what comes as itself.
        if (std::string const* const coding = net::find_header(headers, "content-encoding");
            coding && !trimmed(*coding).empty() && lowered(trimmed(*coding)) != "identity")
            return false;
        std::string const* const type = net::find_header(headers, "content-type");
        std::string const* const disposition = net::find_header(headers, "content-disposition");
        std::string const* const length = net::find_header(headers, "content-length");
        std::optional<std::uint64_t> const read_length = length ? number_of(*length) : std::nullopt;
        bool const length_said = read_length.has_value();
        std::uint64_t const said_length = read_length.value_or(0);
        std::string const folder = m_state->folder();
        if (folder.empty())
            return false;

        if (m_navigation) {
            if (status != 200 || !is_download_response(type ? *type : std::string(), disposition))
                return false;
            // What may be a browser theme is looked at whole before it is
            // anything else: an add-on's package, or a small archive.
            std::string const name = lowered(download_file_name(disposition, m_url));
            std::string const kind = lowered(type ? trimmed(*type) : std::string_view());
            if (name.ends_with(".xpi") || name.ends_with(".crx") || kind.starts_with("application/x-xpinstall")
                || kind.starts_with("application/x-chrome-extension"))
                return false;
            if (name.ends_with(".zip") && length_said && said_length <= 8u * 1024u * 1024u)
                return false;
            DownloadEntry entry;
            entry.file_name = download_file_name(disposition, m_url);
            entry.url = m_url.serialize();
            entry.state = DownloadState::Downloading;
            entry.time = m_state->now();
            entry.referrer = m_referrer;
            entry.container = m_container;
            std::uint64_t const id = m_state->list->add(std::move(entry));
            m_active = m_state->enlist(id);
            if (!m_active) {
                m_state->list->remove(id);
                return false;
            }
        }
        // A navigation's download that cannot be written after all is not
        // listed: the response is the navigation's again.
        struct Unlist {
            FileSink& sink;
            bool keep = false;
            ~Unlist()
            {
                if (keep || !sink.m_navigation)
                    return;
                sink.m_state->list->remove(sink.m_active->id);
                sink.m_state->retire(sink.m_active);
            }
        } unlist { *this };

        std::optional<DownloadEntry> const listed = m_state->list->find(m_active->id);
        if (!listed)
            return false;
        std::uint64_t total = said_length;
        bool append = false;
        if (m_offset > 0 && status == 206) {
            // The rest of the file, from where ours ends: nothing else will do.
            std::string const* const range = net::find_header(headers, "content-range");
            std::optional<ContentRange> const part = range ? content_range_of(*range) : std::nullopt;
            if (!part || part->first != m_offset)
                return false;
            total = part->total != 0 ? part->total : length_said ? m_offset + said_length : 0;
            append = true;
        } else if (status == 200) {
            // The whole file: what was there of it, if anything, is not gone on from.
            m_offset = 0;
        } else {
            return false;
        }

        // Its place in the folder, named when its first bytes are due.
        std::string partial = listed->partial;
        std::string file_name = listed->file_name;
        if (partial.empty()) {
            // The name the response gives it comes before the one asked for.
            std::string const wanted = disposition || listed->file_name.empty() ? download_file_name(disposition, m_url) : listed->file_name;
            file_name = fresh_download_name(folder, wanted);
            if (file_name.empty())
                return false;
            partial = (std::filesystem::path(folder) / (file_name + ".part")).string();
        }
        m_file.open(std::filesystem::path(partial), std::ios::binary | (append ? std::ios::app : std::ios::trunc));
        if (!m_file)
            return false;
        {
            std::lock_guard<std::mutex> const lock(m_active->mutex);
            m_active->partial = partial;
            m_active->samples.clear();
            m_active->samples.emplace_back(Clock::now(), m_offset);
        }
        m_active->received.store(m_offset);
        m_total = total;
        std::string const* const etag = net::find_header(headers, "etag");
        std::string const* const modified = net::find_header(headers, "last-modified");
        std::string const* const ranges = net::find_header(headers, "accept-ranges");
        // (A weak ETag names no exact bytes: a range cannot be asked against it.)
        std::string validator = etag && !trimmed(*etag).starts_with("W/") ? std::string(trimmed(*etag)) : modified ? std::string(trimmed(*modified)) : std::string();
        bool const serves_ranges = status == 206 || (ranges && lowered(trimmed(*ranges)) == "bytes");
        m_state->list->update(m_active->id, [&](DownloadEntry& entry) {
            entry.state = DownloadState::Downloading;
            entry.error.clear();
            entry.file_name = file_name;
            entry.partial = partial;
            entry.path.clear();
            entry.bytes = m_offset;
            entry.total = total;
            entry.ranges = serves_ranges;
            if (!append)
                entry.validator = validator;
            if (type && entry.content_type.empty())
                entry.content_type = *type;
        });
        // One too many, and one that can be gone on with later: it waits.
        if (m_navigation && serves_ranges && !validator.empty() && !m_state->has_room(true)) {
            m_active->stop.store(Stop::Wait);
            m_state->list->update(m_active->id, [](DownloadEntry& entry) { entry.state = DownloadState::Waiting; });
        }
        m_accepted = true;
        unlist.keep = true;
        // A navigation's file is the downloads' to end, wherever the tab goes.
        if (m_navigation && m_stop)
            m_stop->let_be();
        if (m_navigation && m_taken)
            m_taken(m_active->id);
        m_state->changed();
        return true;
    }

    bool write(std::uint8_t const* data, std::size_t size) override
    {
        if (m_active->stop.load() != Stop::None)
            return false;
        m_file.write(reinterpret_cast<char const*>(data), static_cast<std::streamsize>(size));
        if (!m_file) {
            m_disk_failed = true;
            return false;
        }
        std::uint64_t const received = m_active->received.fetch_add(size) + size;
        Clock::time_point const now = Clock::now();
        {
            std::lock_guard<std::mutex> const lock(m_active->mutex);
            m_active->samples.emplace_back(now, received);
            while (m_active->samples.size() > 2 && now - m_active->samples.front().first > std::chrono::seconds(4))
                m_active->samples.pop_front();
        }
        // The list hears of it a few times a second, not at every piece.
        if (now - m_told >= std::chrono::milliseconds(150)) {
            m_told = now;
            m_state->list->note_progress(m_active->id, received);
            m_state->changed();
        }
        return true;
    }

    void end(bool whole) override
    {
        m_file.flush();
        bool const written = static_cast<bool>(m_file);
        m_file.close();
        std::uint64_t const received = m_active->received.load();
        m_state->list->note_progress(m_active->id, received);
        Stop const stop = m_active->stop.load();
        bool const complete = whole && written && (m_total == 0 || received == m_total);
        if (stop == Stop::Cancel)
            m_outcome = Outcome::Canceled;
        else if (complete)
            m_outcome = Outcome::Done;
        else if (stop == Stop::Pause)
            m_outcome = Outcome::Paused;
        else if (stop == Stop::Wait)
            m_outcome = Outcome::Waiting;
        else if (stop == Stop::Shutdown)
            m_outcome = Outcome::Shutdown;
        else if (m_disk_failed || !written) {
            m_outcome = Outcome::Refused;
            m_error = "The file could not be written. The disk may be full.";
        } else {
            m_outcome = Outcome::Lost;
            m_error = "The connection was lost.";
        }
        // A navigation's thread goes back to its navigation: what follows
        // for the download is the manager's from here.
        if (m_navigation) {
            if (m_outcome == Outcome::Lost) {
                m_state->launch(m_active, 0, Outcome::Lost, m_error);
            } else {
                m_state->conclude(m_active, m_outcome, m_error);
                m_state->retire(m_active);
            }
        }
    }

    bool accepted() const { return m_accepted; }
    Outcome outcome() const { return m_outcome; }
    std::string const& error() const { return m_error; }

private:
    std::shared_ptr<State> m_state;
    std::shared_ptr<Active> m_active;
    std::uint64_t m_offset = 0;
    bool m_navigation = false;
    std::string m_referrer;
    std::string m_container;
    std::function<void(std::uint64_t)> m_taken;
    net::Url m_url;
    std::shared_ptr<net::Stopper> m_stop;
    std::ofstream m_file;
    std::uint64_t m_total = 0;
    bool m_accepted = false;
    bool m_disk_failed = false;
    Clock::time_point m_told {};
    Outcome m_outcome = Outcome::None;
    std::string m_error;
};

}

// One asking for the bytes: all of them, or from where the file ends.
std::pair<Outcome, std::string> DownloadManager::State::ask(std::shared_ptr<Active> const& one)
{
    std::optional<DownloadEntry> const listed = list->find(one->id);
    if (!listed)
        return { Outcome::Canceled, {} }; // taken off the list meanwhile
    std::optional<net::Url> const url = net::parse_url(listed->url);
    Fetch asked;
    {
        std::lock_guard<std::mutex> const lock(mutex);
        asked = fetch;
    }
    if (!url || !asked)
        return { Outcome::Refused, "There is no way to ask for it." };
    Request request;
    request.url = *url;
    request.referrer = listed->referrer;
    request.container = listed->container;
    request.headers = listed->headers;
    // On from where the file ends, when the server serves ranges of it;
    // against what it called the file, so that a file that has changed
    // there comes whole instead.
    std::uint64_t offset = 0;
    if (!listed->partial.empty() && listed->ranges) {
        offset = size_of_file(listed->partial);
        if (offset > 0) {
            request.headers.push_back({ "Range", "bytes=" + std::to_string(offset) + "-" });
            if (!listed->validator.empty())
                request.headers.push_back({ "If-Range", listed->validator });
        }
    }
    {
        std::lock_guard<std::mutex> const lock(one->mutex);
        one->partial = listed->partial;
    }
    auto const sink = std::make_shared<FileSink>(shared_from_this(), one, offset);
    net::FetchResult const result = asked(request, sink);
    if (sink->accepted())
        return { sink->outcome(), sink->error() };
    if (one->stop.load() == Stop::Cancel)
        return { Outcome::Canceled, {} };
    if (one->stop.load() == Stop::Pause)
        return { Outcome::Paused, {} };
    if (one->stop.load() == Stop::Shutdown)
        return { Outcome::Shutdown, {} };
    if (!result.response) {
        // Refused by the browser's own lists: asking again changes nothing.
        if (result.error.starts_with("blocked by ") || result.error.starts_with("kept off by "))
            return { Outcome::Refused, result.error };
        return { Outcome::Lost, result.error.empty() ? std::string("The server could not be reached.") : result.error };
    }
    net::FetchResponse const& response = *result.response;
    if (response.status == 416 && offset > 0) {
        // Nothing past what we have: the file is whole, or it is another file now.
        if (listed->total != 0 && offset == listed->total) {
            one->received.store(offset);
            return { Outcome::Done, {} };
        }
        delete_file(listed->partial);
        list->update(one->id, [](DownloadEntry& entry) {
            entry.ranges = false;
            entry.bytes = 0;
        });
        return { Outcome::Lost, "The file on the server has changed." };
    }
    if (response.status == 200 && !response.body_taken) {
        // It came whole and in a coding the file cannot be written in as
        // it arrives: written now, decoded.
        std::string const folder_now = folder();
        std::string file_name = listed->file_name;
        std::string partial = listed->partial;
        if (partial.empty()) {
            std::string const* const disposition = net::find_header(response.headers, "content-disposition");
            file_name = fresh_download_name(folder_now, file_name.empty() ? download_file_name(disposition, response.final_url) : file_name);
            if (folder_now.empty() || file_name.empty())
                return { Outcome::Refused, "There is no downloads folder to write it into." };
            partial = (std::filesystem::path(folder_now) / (file_name + ".part")).string();
        }
        std::ofstream file(std::filesystem::path(partial), std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<char const*>(response.body.data()), static_cast<std::streamsize>(response.body.size()));
        file.flush();
        if (!file)
            return { Outcome::Refused, "The file could not be written. The disk may be full." };
        file.close();
        {
            std::lock_guard<std::mutex> const lock(one->mutex);
            one->partial = partial;
        }
        one->received.store(response.body.size());
        list->update(one->id, [&](DownloadEntry& entry) {
            entry.file_name = file_name;
            entry.partial = partial;
            entry.total = response.body.size();
            entry.bytes = response.body.size();
            if (std::string const* const type = net::find_header(response.headers, "content-type"); type && entry.content_type.empty())
                entry.content_type = *type;
        });
        return { Outcome::Done, {} };
    }
    std::string const answered = "The server answered " + std::to_string(response.status) + (response.status_text.empty() ? "" : " " + response.status_text) + ".";
    list->update(one->id, [&](DownloadEntry& entry) { entry.refused = response.status; });
    if (response.status >= 500 || response.status == 408 || response.status == 429)
        return { Outcome::Lost, answered };
    if (response.status == 206 || response.status == 200) {
        // A range that is not the one asked for: from the start, next time.
        delete_file(listed->partial);
        list->update(one->id, [](DownloadEntry& entry) {
            entry.ranges = false;
            entry.bytes = 0;
        });
        return { Outcome::Lost, "The server sent another part of the file than was asked for." };
    }
    return { Outcome::Refused, answered };
}

// A download's thread: asked for, and after a lost connection asked for
// again, each time after a longer wait, until it is whole, the reader
// stops it, or it has been lost too often.
void DownloadManager::State::work(std::shared_ptr<Active> const& one, int lost, Outcome last, std::string error)
{
    for (;;) {
        if (last == Outcome::None)
            std::tie(last, error) = ask(one);
        if (last != Outcome::Lost) {
            conclude(one, last, error);
            break;
        }
        int tries = 0;
        int wait_ms = 0;
        {
            std::lock_guard<std::mutex> const lock(mutex);
            tries = retries;
            wait_ms = first_wait_ms;
        }
        if (++lost > tries) {
            conclude(one, Outcome::Refused, error);
            break;
        }
        for (int i = 1; i < lost; ++i)
            wait_ms = std::min(wait_ms * 3, longest_wait_ms);
        // The list says why it waits, and the wait ends early for a word
        // from the reader.
        list->update(one->id, [&](DownloadEntry& entry) { entry.error = error + " Trying again."; });
        changed();
        Clock::time_point const until = Clock::now() + std::chrono::milliseconds(wait_ms);
        while (Clock::now() < until && one->stop.load() == Stop::None)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        Stop const stop = one->stop.load();
        if (stop != Stop::None) {
            conclude(one, stop == Stop::Pause ? Outcome::Paused : stop == Stop::Cancel ? Outcome::Canceled : Outcome::Shutdown, {});
            break;
        }
        list->update(one->id, [](DownloadEntry& entry) { entry.error.clear(); });
        last = Outcome::None;
    }
    retire(one);
}

// What the list says of a download once an asking for it has ended for good.
void DownloadManager::State::conclude(std::shared_ptr<Active> const& one, Outcome outcome, std::string const& error)
{
    std::string partial;
    {
        std::lock_guard<std::mutex> const lock(one->mutex);
        partial = one->partial;
    }
    std::uint64_t const received = one->received.load();
    switch (outcome) {
    case Outcome::Done: {
        std::optional<DownloadEntry> const listed = list->find(one->id);
        if (!listed) {
            delete_file(partial);
            break;
        }
        std::lock_guard<std::mutex> const place(placing);
        // Where the reader chose, if they were asked and have answered:
        // over whatever is there, as the chooser warned.
        std::string const chosen = list->find(one->id).value_or(*listed).destination;
        // Else under the name it was given when it began — or a fresh one,
        // if a file has taken that name since.
        std::error_code failed;
        std::string const folder_now = std::filesystem::path(partial).parent_path().string();
        std::string name = listed->file_name;
        std::filesystem::path target = std::filesystem::path(folder_now) / name;
        if (!chosen.empty()) {
            target = std::filesystem::path(chosen);
            name = target.filename().string();
            std::string why_not;
            if (!move_file(partial, chosen, why_not))
                failed = std::make_error_code(std::errc::io_error);
        } else if (std::filesystem::exists(target, failed)) {
            // (Our own partial file stands in the way of its own name.)
            std::filesystem::path const aside = std::filesystem::path(partial + ".done");
            std::filesystem::rename(partial, aside, failed);
            std::string const fresh = failed ? std::string() : fresh_download_name(folder_now, name);
            if (!fresh.empty()) {
                name = fresh;
                target = std::filesystem::path(folder_now) / name;
            }
            if (!failed)
                std::filesystem::rename(aside, target, failed);
        } else {
            std::filesystem::rename(partial, target, failed);
        }
        if (failed) {
            list->update(one->id, [&](DownloadEntry& entry) {
                entry.state = DownloadState::Failed;
                entry.error = "The file arrived but could not be given its name: " + failed.message() + ".";
            });
            break;
        }
        std::optional<net::Url> const source = net::parse_url(listed->url);
        mark_download(target.string(), source ? *source : net::Url {}, listed->referrer);
        std::int64_t const finished = now();
        list->update(one->id, [&](DownloadEntry& entry) {
            entry.state = DownloadState::Done;
            entry.error.clear();
            entry.file_name = name;
            entry.path = target.string();
            entry.partial.clear();
            entry.bytes = size_of_file(target.string());
            entry.total = entry.bytes;
            entry.time = finished;
        });
        break;
    }
    case Outcome::Paused:
        list->update(one->id, [&](DownloadEntry& entry) {
            entry.state = DownloadState::Paused;
            entry.error.clear();
            entry.bytes = received;
        });
        break;
    case Outcome::Waiting:
        list->update(one->id, [&](DownloadEntry& entry) {
            entry.state = DownloadState::Waiting;
            entry.bytes = received;
        });
        break;
    case Outcome::Canceled:
        delete_file(partial);
        list->update(one->id, [](DownloadEntry& entry) {
            entry.state = DownloadState::Canceled;
            entry.error.clear();
            entry.partial.clear();
            entry.bytes = 0;
        });
        break;
    case Outcome::Refused:
    case Outcome::Lost:
        list->update(one->id, [&](DownloadEntry& entry) {
            entry.state = DownloadState::Failed;
            entry.error = error.empty() ? std::string("It could not be downloaded.") : error;
            entry.bytes = received;
        });
        break;
    case Outcome::Shutdown:
    case Outcome::None:
        break;
    }
    changed();
}

// A download no longer on its way: off the manager's hands — and back on
// them at once, if the reader asked for it to go on while it was stopping.
void DownloadManager::State::retire(std::shared_ptr<Active> const& one)
{
    bool const again = one->again.load();
    {
        std::lock_guard<std::mutex> const lock(mutex);
        auto const found = active.find(one->id);
        if (found != active.end() && found->second == one)
            active.erase(found);
        ++handing_on;
    }
    if (again)
        resume(one->id, false);
    next_turns();
    {
        std::lock_guard<std::mutex> const lock(mutex);
        --handing_on;
        idle.notify_all();
    }
    changed();
}

// Those that wait begin, the oldest first, for as long as there is room.
void DownloadManager::State::next_turns()
{
    std::lock_guard<std::mutex> const turn(turns);
    std::vector<DownloadEntry> const listed = list->entries();
    for (auto it = listed.rbegin(); it != listed.rend() && has_room(); ++it) {
        if (it->state == DownloadState::Waiting)
            begin(it->id);
    }
}

// One that is listed and not on its way is asked for.
bool DownloadManager::State::begin(std::uint64_t id)
{
    std::shared_ptr<Active> const one = enlist(id);
    if (!one)
        return false;
    list->update(id, [](DownloadEntry& entry) {
        entry.state = DownloadState::Downloading;
        entry.error.clear();
    });
    launch(one, 0, Outcome::None, {});
    return true;
}

bool DownloadManager::State::resume(std::uint64_t id, bool now)
{
    std::lock_guard<std::mutex> const turn(turns);
    std::optional<DownloadEntry> const listed = list->find(id);
    if (!listed || listed->state == DownloadState::Done)
        return false;
    {
        std::lock_guard<std::mutex> const lock(mutex);
        auto const found = active.find(id);
        if (found != active.end()) {
            // Still being stopped: it goes on as soon as it has.
            if (found->second->stop.load() != Stop::Pause)
                return false;
            found->second->again.store(true);
            return true;
        }
    }
    if (!now && !has_room()) {
        list->update(id, [](DownloadEntry& entry) {
            entry.state = DownloadState::Waiting;
            entry.error.clear();
        });
    } else if (!begin(id)) {
        return false;
    }
    changed();
    return true;
}

DownloadManager::DownloadManager(std::shared_ptr<DownloadList> list)
    : m_state(std::make_shared<State>())
{
    m_state->list = std::move(list);
}

DownloadManager::~DownloadManager()
{
    {
        std::lock_guard<std::mutex> const lock(m_state->wake_mutex);
        m_state->wake = nullptr;
    }
    std::vector<State::Worker> workers;
    {
        std::lock_guard<std::mutex> const lock(m_state->mutex);
        m_state->closing = true;
        for (auto& [id, one] : m_state->active)
            one->stop.store(Stop::Shutdown);
        workers = std::move(m_state->workers);
        m_state->workers.clear();
    }
    for (State::Worker& worker : workers)
        worker.thread.join();
}

void DownloadManager::set_fetch(Fetch fetch)
{
    std::lock_guard<std::mutex> const lock(m_state->mutex);
    m_state->fetch = std::move(fetch);
}

void DownloadManager::set_directory(std::string directory)
{
    std::lock_guard<std::mutex> const lock(m_state->mutex);
    m_state->directory = std::move(directory);
}

void DownloadManager::set_clock(std::function<std::int64_t()> unix_now)
{
    std::lock_guard<std::mutex> const lock(m_state->mutex);
    m_state->clock = std::move(unix_now);
}

void DownloadManager::set_on_change(std::function<void()> wake)
{
    std::lock_guard<std::mutex> const lock(m_state->wake_mutex);
    m_state->wake = std::move(wake);
}

void DownloadManager::set_retries(int count, int first_wait_ms)
{
    std::lock_guard<std::mutex> const lock(m_state->mutex);
    m_state->retries = std::max(0, count);
    m_state->first_wait_ms = std::max(0, first_wait_ms);
}

void DownloadManager::set_retry_count(int count)
{
    std::lock_guard<std::mutex> const lock(m_state->mutex);
    m_state->retries = std::max(0, count);
}

void DownloadManager::set_at_once(int count)
{
    {
        std::lock_guard<std::mutex> const lock(m_state->mutex);
        m_state->at_once = std::max(0, count);
    }
    m_state->next_turns();
    m_state->changed();
}

std::string DownloadManager::directory() const { return m_state->folder(); }

std::uint64_t DownloadManager::start(net::Url const& url, std::string referrer, std::string container, std::string name,
    std::vector<net::Header> headers, std::string destination)
{
    if (m_state->folder().empty())
        return 0;
    DownloadEntry entry;
    entry.file_name = name.empty() ? download_file_name(nullptr, url) : std::move(name);
    entry.url = url.serialize();
    entry.time = m_state->now();
    entry.referrer = std::move(referrer);
    entry.container = std::move(container);
    entry.headers = std::move(headers);
    entry.destination = std::move(destination);
    std::uint64_t id = 0;
    {
        std::lock_guard<std::mutex> const turn(m_state->turns);
        bool const room = m_state->has_room();
        entry.state = room ? DownloadState::Downloading : DownloadState::Waiting;
        id = m_state->list->add(std::move(entry));
        if (room && !m_state->begin(id)) {
            m_state->list->remove(id);
            return 0;
        }
    }
    m_state->changed();
    return id;
}

std::shared_ptr<net::BodySink> DownloadManager::navigation_sink(std::string referrer, std::string container, std::function<void(std::uint64_t id)> taken)
{
    return std::make_shared<FileSink>(m_state, std::move(referrer), std::move(container), std::move(taken));
}

bool DownloadManager::pause(std::uint64_t id)
{
    {
        std::lock_guard<std::mutex> const lock(m_state->mutex);
        auto const found = m_state->active.find(id);
        if (found == m_state->active.end()) {
            // (One that waits its turn is not on its way to be stopped.)
            std::optional<DownloadEntry> const listed = m_state->list->find(id);
            if (!listed || listed->state != DownloadState::Waiting)
                return false;
        } else if (Stop const stop = found->second->stop.load(); stop != Stop::None && stop != Stop::Wait) {
            return false;
        } else {
            found->second->stop.store(Stop::Pause);
            found->second->again.store(false);
        }
    }
    // Said at once: the bytes on their way stop at the next piece.
    m_state->list->update(id, [](DownloadEntry& entry) {
        entry.state = DownloadState::Paused;
        entry.error.clear();
    });
    m_state->changed();
    return true;
}

bool DownloadManager::resume(std::uint64_t id, bool now)
{
    return m_state->resume(id, now);
}

std::size_t DownloadManager::pause_all()
{
    // (Those that wait first: one held up on its way would give them its turn.)
    std::vector<DownloadEntry> const listed = m_state->list->entries();
    std::size_t count = 0;
    for (DownloadState const state : { DownloadState::Waiting, DownloadState::Downloading }) {
        for (DownloadEntry const& entry : listed)
            count += entry.state == state && pause(entry.id) ? 1 : 0;
    }
    return count;
}

std::size_t DownloadManager::resume_all()
{
    std::vector<DownloadEntry> const listed = m_state->list->entries();
    std::size_t count = 0;
    for (auto it = listed.rbegin(); it != listed.rend(); ++it)
        count += it->state == DownloadState::Paused && resume(it->id) ? 1 : 0;
    return count;
}

std::size_t DownloadManager::retry_failed()
{
    std::vector<DownloadEntry> const listed = m_state->list->entries();
    std::size_t count = 0;
    for (auto it = listed.rbegin(); it != listed.rend(); ++it)
        count += it->state == DownloadState::Failed && !it->url.empty() && resume(it->id) ? 1 : 0;
    return count;
}

void DownloadManager::look_for_files(std::size_t how_many)
{
    std::vector<DownloadEntry> looked_for;
    for (DownloadEntry& entry : m_state->list->entries()) {
        if (entry.state == DownloadState::Done && !entry.path.empty() && looked_for.size() < how_many)
            looked_for.push_back(std::move(entry));
    }
    std::lock_guard<std::mutex> const lock(m_state->mutex);
    // (One look at a time: a folder that does not answer holds up one thread.)
    if (looked_for.empty() || m_state->closing || m_state->looking > 0)
        return;
    ++m_state->looking;
    m_state->run([self = m_state, looked_for = std::move(looked_for)] {
        for (DownloadEntry const& entry : looked_for) {
            std::error_code error;
            bool const missing = !std::filesystem::exists(entry.path, error);
            if (missing != entry.missing)
                self->list->update(entry.id, [missing](DownloadEntry& now) { now.missing = missing; });
        }
        {
            std::lock_guard<std::mutex> const done(self->mutex);
            --self->looking;
            self->idle.notify_all();
        }
        self->changed();
    });
}

bool DownloadManager::cancel(std::uint64_t id)
{
    std::optional<DownloadEntry> const listed = m_state->list->find(id);
    if (!listed || listed->state == DownloadState::Done || listed->state == DownloadState::Canceled)
        return false;
    bool on_its_way = false;
    {
        std::lock_guard<std::mutex> const lock(m_state->mutex);
        auto const found = m_state->active.find(id);
        if (found != m_state->active.end()) {
            found->second->stop.store(Stop::Cancel);
            found->second->again.store(false);
            on_its_way = true;
        }
    }
    // (One on its way deletes its own file when it has let go of it.)
    if (!on_its_way)
        delete_file(listed->partial);
    m_state->list->update(id, [&](DownloadEntry& entry) {
        entry.state = DownloadState::Canceled;
        entry.error.clear();
        entry.bytes = 0;
        if (!on_its_way)
            entry.partial.clear();
    });
    m_state->changed();
    return true;
}

bool DownloadManager::remove(std::uint64_t id)
{
    std::optional<DownloadEntry> const listed = m_state->list->find(id);
    if (!listed)
        return false;
    bool on_its_way = false;
    {
        std::lock_guard<std::mutex> const lock(m_state->mutex);
        auto const found = m_state->active.find(id);
        if (found != m_state->active.end()) {
            found->second->stop.store(Stop::Cancel);
            found->second->again.store(false);
            on_its_way = true;
        }
    }
    if (!on_its_way && listed->state != DownloadState::Done)
        delete_file(listed->partial);
    m_state->list->remove(id);
    m_state->changed();
    return true;
}

bool DownloadManager::set_destination(std::uint64_t id, std::string path)
{
    if (path.empty())
        return false;
    std::lock_guard<std::mutex> const place(m_state->placing);
    std::optional<DownloadEntry> const listed = m_state->list->find(id);
    if (!listed)
        return false;
    std::string const name = std::filesystem::path(path).filename().string();
    if (listed->state == DownloadState::Done) {
        if (listed->path.empty())
            return false;
        std::string why_not;
        if (listed->path != path && !move_file(listed->path, path, why_not))
            return false;
        m_state->list->update(id, [&](DownloadEntry& entry) {
            entry.path = path;
            entry.file_name = name;
            entry.destination = path;
        });
    } else {
        m_state->list->update(id, [&](DownloadEntry& entry) {
            entry.destination = path;
            entry.file_name = name;
        });
    }
    m_state->changed();
    return true;
}

double DownloadManager::speed(std::uint64_t id) const
{
    std::shared_ptr<Active> one;
    {
        std::lock_guard<std::mutex> const lock(m_state->mutex);
        auto const found = m_state->active.find(id);
        if (found == m_state->active.end())
            return 0;
        one = found->second;
    }
    std::lock_guard<std::mutex> const lock(one->mutex);
    if (one->samples.size() < 2)
        return 0;
    Clock::time_point const now = Clock::now();
    // Nothing for a few seconds is no speed at all.
    if (now - one->samples.back().first > std::chrono::seconds(3))
        return 0;
    double const seconds = std::chrono::duration<double>(one->samples.back().first - one->samples.front().first).count();
    if (seconds <= 0)
        return 0;
    return static_cast<double>(one->samples.back().second - one->samples.front().second) / seconds;
}

bool DownloadManager::busy() const
{
    std::lock_guard<std::mutex> const lock(m_state->mutex);
    return !m_state->active.empty() || m_state->handing_on > 0 || m_state->looking > 0;
}

bool DownloadManager::stopping() const
{
    std::lock_guard<std::mutex> const lock(m_state->mutex);
    return std::any_of(m_state->active.begin(), m_state->active.end(), [](auto const& one) { return one.second->stop.load() != Stop::None; });
}

void DownloadManager::wait_idle() const
{
    std::unique_lock<std::mutex> lock(m_state->mutex);
    m_state->idle.wait(lock, [this] { return m_state->active.empty() && m_state->handing_on == 0 && m_state->looking == 0; });
}

}
