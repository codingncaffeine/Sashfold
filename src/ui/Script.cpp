#include "ui/Script.h"
#include "a11y/Tree.h"
#include "ui/ChromeAccessibility.h"
#include "ui/DialogSheet.h"
#include "ui/PageDialogs.h"
#include "ui/SpellService.h"

#include "core/Ascii.h"
#include "core/Png.h"
#include "core/Unicode.h"
#include "js/Runtime.h"
#include "media/H264Accelerator.h"
#include "media/Vp9Accelerator.h"
#include "platform/Clipboard.h"
#include "platform/Notifier.h"
#include "platform/Presence.h"
#include "ui/Theme.h"
#include "platform/Random.h"
#include "ui/AddonsPage.h"
#include "ui/ThemeImport.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <ostream>
#include <sstream>
#include <thread>
#include <vector>

namespace sashfold::ui {

namespace {

using platform::Key;
using platform::KeyEvent;

std::string trim(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r'))
        text.remove_suffix(1);
    return std::string(text);
}

std::vector<std::string> words(std::string const& text)
{
    std::vector<std::string> out;
    std::istringstream stream(text);
    std::string word;
    while (stream >> word)
        out.push_back(word);
    return out;
}

std::optional<int> to_int(std::string const& text)
{
    int value = 0;
    auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc() || end != text.data() + text.size())
        return std::nullopt;
    return value;
}

std::optional<std::vector<std::uint8_t>> read_file(std::filesystem::path const& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return std::nullopt;
    std::ostringstream stream;
    stream << file.rdbuf();
    std::string const text = std::move(stream).str();
    return std::vector<std::uint8_t>(text.begin(), text.end());
}

bool write_file(std::filesystem::path const& path, std::vector<std::uint8_t> const& bytes)
{
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    std::ofstream file(path, std::ios::binary);
    if (!file)
        return false;
    file.write(reinterpret_cast<char const*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return static_cast<bool>(file);
}

std::optional<KeyEvent> parse_chord(std::string const& chord)
{
    KeyEvent event;
    std::string name;
    std::size_t start = 0;
    while (true) {
        std::size_t const plus = chord.find('+', start);
        std::string part = chord.substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        for (char& c : part)
            c = static_cast<char>(to_ascii_lowercase(static_cast<unsigned char>(c)));
        if (plus == std::string::npos) {
            name = part;
            break;
        }
        if (part == "ctrl" || part == "control")
            event.ctrl = true;
        else if (part == "shift")
            event.shift = true;
        else if (part == "alt")
            event.alt = true;
        else
            return std::nullopt;
        start = plus + 1;
    }
    static constexpr std::pair<char const*, Key> named[] = {
        { "enter", Key::Enter }, { "return", Key::Enter }, { "escape", Key::Escape },
        { "esc", Key::Escape }, { "backspace", Key::Backspace }, { "delete", Key::Delete },
        { "tab", Key::Tab }, { "space", Key::Space }, { "left", Key::Left },
        { "right", Key::Right }, { "up", Key::Up }, { "down", Key::Down }, { "home", Key::Home },
        { "end", Key::End }, { "pageup", Key::PageUp }, { "pagedown", Key::PageDown },
        { "f4", Key::F4 }, { "f5", Key::F5 }, { "f10", Key::F10 }, { "f12", Key::F12 }, { "menu", Key::Menu },
    };
    for (auto const& [text, key] : named) {
        if (name == text) {
            event.key = key;
            return event;
        }
    }
    if (name.size() == 1 && is_ascii_alphanumeric(static_cast<unsigned char>(name[0]))) {
        event.key = Key::Letter;
        event.letter = static_cast<char32_t>(to_ascii_lowercase(static_cast<unsigned char>(name[0])))
            - (is_ascii_alpha(static_cast<unsigned char>(name[0])) ? 0x20 : 0);
        return event;
    }
    // Punctuation: by name for those the chord's own syntax takes ('+'),
    // and as itself otherwise (ctrl+[, ctrl+-).
    static constexpr std::pair<char const*, char32_t> punctuation[] = {
        { "plus", U'+' }, { "equal", U'=' }, { "minus", U'-' },
    };
    for (auto const& [text, c] : punctuation) {
        if (name == text) {
            event.key = Key::Letter;
            event.letter = c;
            return event;
        }
    }
    if (name.size() == 1 && name[0] > 0x20 && name[0] < 0x7F) {
        event.key = Key::Letter;
        event.letter = static_cast<char32_t>(name[0]);
        return event;
    }
    return std::nullopt;
}

// The desktop's notifier as a script has it: what the pages show is kept
// for the script to read, and the script says what the reader did with it.
// Nothing reaches a desktop.
class ScriptedNotifier final : public platform::Notifier {
public:
    struct Shown {
        std::uint64_t id = 0;
        platform::Notice notice;
        std::uint64_t replaces = 0;
        bool gone = false;
    };
    std::vector<Shown> shown;

    bool available() const override { return true; }
    std::uint64_t show(platform::Notice const& notice, std::uint64_t replaces) override
    {
        for (Shown& before : shown)
            before.gone = before.gone || before.id == replaces;
        shown.push_back(Shown { ++m_last, notice, replaces, false });
        m_events.push_back(Event { Event::Kind::Shown, m_last, {} });
        return m_last;
    }
    void close(std::uint64_t id) override { say(Event::Kind::Closed, id); }
    std::vector<Event> take_events() override { return std::exchange(m_events, {}); }
    bool has_events() const { return !m_events.empty(); }

    // What the reader does to the nth notice shown (from 1): presses it,
    // or dismisses it. False when there is no such notice showing.
    bool press(std::size_t n) { return n >= 1 && n <= shown.size() && !shown[n - 1].gone && (m_events.push_back(Event { Event::Kind::Clicked, shown[n - 1].id, "token-" + std::to_string(n) }), true); }
    bool dismiss(std::size_t n) { return n >= 1 && n <= shown.size() && say(Event::Kind::Closed, shown[n - 1].id); }

private:
    bool say(Event::Kind kind, std::uint64_t id)
    {
        for (Shown& one : shown) {
            if (one.id == id && !one.gone) {
                one.gone = kind == Event::Kind::Closed;
                m_events.push_back(Event { kind, id, {} });
                return true;
            }
        }
        return false;
    }
    std::uint64_t m_last = 0;
    std::vector<Event> m_events;
};

// Downloads as a script has them: fetched whole by the browser's own way,
// then handed on as a server would send them — held up after so many bytes
// until the script lets them go, or lost there — with ranges of the file
// served, so that one held up or lost can be gone on with.
struct ScriptedDownloads {
    std::mutex mutex;
    std::size_t hold = 0; // a fetch waits once this many of its bytes have gone; 0: none waits
    int lose = 0; // the next so many fetches lose their connection where they would have waited
    std::atomic<int> held { 0 }; // fetches waiting now

    net::FetchResult fetch(DownloadManager::Fetch const& real, DownloadManager::Request const& request,
        std::shared_ptr<net::BodySink> const& sink)
    {
        struct Keep final : net::BodySink {
            std::vector<std::uint8_t> bytes;
            int status = 0;
            std::vector<net::Header> headers;
            bool taken = false;
            bool accepts(int the_status, std::vector<net::Header> const& the_headers) override
            {
                status = the_status;
                headers = the_headers;
                taken = true;
                return true;
            }
            bool write(std::uint8_t const* data, std::size_t size) override
            {
                bytes.insert(bytes.end(), data, data + size);
                return true;
            }
            void end(bool) override { }
        };
        auto const keep = std::make_shared<Keep>();
        DownloadManager::Request plain = request;
        plain.headers.clear();
        net::FetchResult result = real(plain, keep);
        if (!result.response || !keep->taken)
            return result;
        std::vector<std::uint8_t> const& all = keep->bytes;
        // The version of the file is its length: enough for a script.
        std::string const etag = "\"" + std::to_string(all.size()) + "\"";
        std::size_t first = 0;
        std::string const* const range = net::find_header(request.headers, "range");
        std::string const* const if_range = net::find_header(request.headers, "if-range");
        if (range && range->starts_with("bytes=") && (!if_range || *if_range == etag))
            first = static_cast<std::size_t>(std::strtoull(range->c_str() + 6, nullptr, 10));
        if (first == 0 || first > all.size())
            first = 0;
        net::FetchResponse& response = *result.response;
        std::erase_if(response.headers, [](net::Header const& header) {
            std::string name = header.name;
            for (char& c : name)
                c = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
            return name == "content-length" || name == "accept-ranges" || name == "etag" || name == "content-range";
        });
        response.headers = keep->headers.empty() ? response.headers : keep->headers;
        response.headers.push_back({ "Content-Length", std::to_string(all.size() - first) });
        response.headers.push_back({ "Accept-Ranges", "bytes" });
        response.headers.push_back({ "ETag", etag });
        if (first > 0)
            response.headers.push_back({ "Content-Range", "bytes " + std::to_string(first) + "-" + std::to_string(all.size() - 1) + "/" + std::to_string(all.size()) });
        response.status = first > 0 ? 206 : keep->status;
        response.body_taken = false;
        sink->request(request.url);
        if (!sink->accepts(response.status, response.headers)) {
            response.body = all;
            return result;
        }
        std::size_t const remaining = all.size() - first;
        std::size_t stop_at = remaining;
        bool lost = false;
        {
            std::lock_guard<std::mutex> const lock(mutex);
            if (hold != 0 && hold < remaining) {
                stop_at = hold;
                if (lose > 0) {
                    --lose;
                    lost = true;
                }
            }
        }
        auto const stopped = [&](char const* why) {
            sink->end(false);
            return net::FetchResult { std::nullopt, why };
        };
        if (!sink->write(all.data() + first, stop_at))
            return stopped("the body was not taken to its end");
        if (stop_at < remaining) {
            if (lost)
                return stopped("the connection was lost");
            // Waiting to be let go: the sink is asked now and then whether
            // it still wants the rest.
            ++held;
            for (;;) {
                {
                    std::lock_guard<std::mutex> const lock(mutex);
                    if (hold == 0)
                        break;
                }
                if (!sink->write(all.data(), 0)) {
                    --held;
                    return stopped("the body was not taken to its end");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            --held;
            if (!sink->write(all.data() + first + stop_at, remaining - stop_at))
                return stopped("the body was not taken to its end");
        }
        sink->end(true);
        response.body_taken = true;
        return result;
    }
};

// The desktop's file chooser as a script has it: it opens when a page asks,
// and answers what `choose-files` says (no paths: cancelled).
struct ChooserAnswer {
    std::optional<std::vector<std::string>> paths;
    int opened = 0;
    platform::FileChoice last;
    bool unavailable = false; // a desktop with no chooser: the window shows its own
};
class ScriptedChooser final : public platform::FileChooser {
public:
    explicit ScriptedChooser(std::shared_ptr<ChooserAnswer> answer)
        : m_answer(std::move(answer))
    {
    }
    std::optional<std::vector<std::string>> take_result() override { return std::exchange(m_answer->paths, std::nullopt); }
    bool unavailable() const override { return m_answer->unavailable; }

private:
    std::shared_ptr<ChooserAnswer> m_answer;
};


// The script's clock, in milliseconds. It is read on other threads than
// the script's (a page that has a thread of its own asks it the time
// there) and by what the browser was handed to read it with, which the
// browser may keep after the script has run. So it is no part of the runner
// that anything points into: whoever reads it holds it, and it is read and
// moved whole.
class ScriptClock {
public:
    ScriptClock(double ms = 0)
        : m_ms(std::make_shared<std::atomic<double>>(ms))
    {
    }
    operator double() const { return m_ms->load(); }
    // (Only the script's own thread moves it.)
    ScriptClock& operator+=(double ms)
    {
        m_ms->store(m_ms->load() + ms);
        return *this;
    }
    ScriptClock& operator=(double ms)
    {
        m_ms->store(ms);
        return *this;
    }
    std::function<double()> reader() const
    {
        return [ms = m_ms] { return ms->load(); };
    }

private:
    std::shared_ptr<std::atomic<double>> m_ms;
};

struct Runner {
    Browser& browser;
    std::filesystem::path directory;
    bool update_goldens;
    std::ostream& out;
    ScriptResult result;
    int line_number = 0;
    // The pages' clock: virtual, moved by `advance`, so a timer fires when
    // the script says and the run is the same on every machine.
    ScriptClock clock_ms = 0;
    std::string held_session; // the last session-save without a path
    Profile marked; // the shell's counters when the script last marked them
    std::string stem; // the script's own name: what a folder made for it is named by
    // The rest of the script needs what this machine has not (require-*):
    // it stops, passing, having said why.
    bool skipping = false;
    // The folders made for the script among the system's temporary ones, by
    // what they are for. They are this run's own, since the same script may
    // be running twice at once; taken away again once the script has passed,
    // and kept after a failure for what they hold to be read.
    std::map<std::string, std::filesystem::path> own_folders {};
    std::filesystem::path folder_of_its_own(std::string const& purpose)
    {
        std::filesystem::path& folder = own_folders[purpose];
        if (folder.empty()) {
            std::array<std::uint8_t, 8> random {};
            platform::fill_random(random);
            std::string run;
            for (std::uint8_t const byte : random)
                run += "0123456789abcdef"[byte % 16];
            folder = std::filesystem::temp_directory_path() / ("sashfold-script-" + stem + "-" + purpose + "-" + run);
        }
        return folder;
    }
    std::map<std::string, std::string> held_profile_files {}; // profile-save's, by name
    // What the browser last asked the desktop to open or show: "open" or
    // "show", a space, and the file's path. A script's desktop opens nothing.
    std::shared_ptr<std::string> opened = std::make_shared<std::string>();
    // Whether that desktop takes what it is asked (`desktop-refuses`: it no longer does).
    std::shared_ptr<bool> desktop_refuses = std::make_shared<bool>(false);
    // The downloads' way to their files, which the script can hold up.
    std::shared_ptr<ScriptedDownloads> downloads = std::make_shared<ScriptedDownloads>();

    void fail(std::string const& what)
    {
        ++result.failures;
        out << "FAIL line " << line_number << ": " << what << "\n";
    }

    ScriptedNotifier notifier {}; // the browser's, once `notifier` says so
    std::vector<std::string> raised {}; // the tokens the window was raised with, in order
    // What the last drag handed to the desktop carried and allowed (`none`
    // while none was).
    std::shared_ptr<std::string> drag_out = std::make_shared<std::string>("none");
    std::shared_ptr<ChooserAnswer> chooser = std::make_shared<ChooserAnswer>();
    // A drag from another program as a script plays it: the formats it offers
    // with their data, and what the window was last told a drop would do.
    std::vector<std::pair<std::string, std::string>> os_drag_offer {};
    std::shared_ptr<std::string> os_drag_answer = std::make_shared<std::string>("none");
    ScriptExtension extension {}; // the test program's own commands
    // The platform's accessibility bridge, once `accessibility-serve` opened
    // it, and how its thread wakes this one.
    std::unique_ptr<WindowAccessibility> accessibility {};
    struct Wake {
        std::mutex lock;
        std::condition_variable woken;
        bool pending = false;
    };
    std::shared_ptr<Wake> accessibility_wake = std::make_shared<Wake>();
    // Where a program that drives the browser reads what test extensions
    // say, a line of JSON each (`extension-tests`).
    struct TestLines {
        std::mutex lock;
        std::ofstream file;
        std::string said;
        void say(std::string const& line)
        {
            std::lock_guard<std::mutex> const hold(lock);
            said += line + "\n";
            if (!file.is_open())
                return;
            file << line << "\n";
            file.flush();
        }
    };
    std::shared_ptr<TestLines> test_lines {};

    // Commands a tool appends to a file while the script waits, each run as a
    // script line once its line is whole; how many have run is written to the
    // file beside it, named with ".done" after.
    struct FollowedFile {
        std::uintmax_t read = 0;
        int run = 0;
        std::string partial;
    };
    void run_added(std::filesystem::path const& commands, FollowedFile& state)
    {
        std::ifstream in(commands, std::ios::binary);
        if (!in)
            return;
        in.seekg(static_cast<std::streamoff>(state.read));
        std::string const chunk((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (chunk.empty())
            return;
        state.read += chunk.size();
        state.partial += chunk;
        std::size_t end;
        bool ran = false;
        while ((end = state.partial.find('\n')) != std::string::npos) {
            std::string const line = state.partial.substr(0, end);
            state.partial.erase(0, end + 1);
            run_line(line);
            ++state.run;
            ran = true;
        }
        if (ran) {
            std::filesystem::path done = commands;
            done += ".done";
            std::filesystem::path part = done;
            part += ".part";
            std::ofstream(part, std::ios::binary | std::ios::trunc) << state.run << "\n";
            std::error_code error;
            std::filesystem::rename(part, done, error);
        }
    }

    // That long by the wall clock, and the script's clock with it, the shell
    // taking its turns and `each` being called at every one.
    template<typename Each>
    void pass_by_the_wall(int ms, Each const& each)
    {
        auto const began = std::chrono::steady_clock::now();
        double const clock_began = clock_ms;
        for (;;) {
            auto const passed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();
            clock_ms = clock_began + static_cast<double>(std::min<long long>(passed, ms));
            browser.clock_moved();
            settle();
            each();
            if (passed >= ms || skipping)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    // `accessibility-serve <ms> [<file> [<commands>]]`: the window's loop, run for real
    // time with the bridge open (on the bus the environment names), until
    // the time is up or the file is there — what lets a tool on an isolated
    // bus read the window and act on it with no window on a display.
    void serve_accessibility(int ms, std::optional<std::filesystem::path> const& until,
        std::optional<std::filesystem::path> const& commands = std::nullopt)
    {
        FollowedFile added;
        if (!accessibility) {
            accessibility = std::make_unique<WindowAccessibility>();
            accessibility->open("Sashfold", [wake = accessibility_wake] {
                {
                    std::lock_guard<std::mutex> const hold(wake->lock);
                    wake->pending = true;
                }
                wake->woken.notify_one();
            });
        }
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (std::chrono::steady_clock::now() < deadline) {
            std::error_code error;
            if (until && std::filesystem::exists(*until, error))
                break;
            if (commands)
                run_added(*commands, added);
            while (browser.load_ready())
                browser.tick();
            browser.run_scripts();
            accessibility->turn(browser, browser.window_active());
            std::unique_lock<std::mutex> hold(accessibility_wake->lock);
            accessibility_wake->woken.wait_for(hold, std::chrono::milliseconds(20), [this] { return accessibility_wake->pending; });
            accessibility_wake->pending = false;
        }
    }

    // Loads, then the scripts they set going, then the loads those queued.
    void settle()
    {
        // With the pages on threads of their own (the browser's --script
        // with SASHFOLD_SCRIPT_THREADS=1, or a test program that gave them
        // theirs) what a step set going comes back in real time: waited
        // for until nothing has been owed for a moment and no page is in the
        // middle of a turn (a few seconds at most: a page may never rest).
        if (browser.page_threads()) {
            // (By the clock and not by turns alone: a sleep of 2 ms takes 15
            // on some systems, and a script of many steps minutes.)
            using clock = std::chrono::steady_clock;
            clock::time_point const began = clock::now();
            clock::time_point rested = began;
            for (int quiet = 0; quiet < 8 || clock::now() - rested < std::chrono::milliseconds(120);) {
                auto const waited = clock::now() - began;
                if (waited > std::chrono::seconds(12))
                    break;
                bool const busy = browser.has_pending_load() || (waited < std::chrono::seconds(6) && browser.pages_at_work());
                browser.tick();
                browser.run_scripts();
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                ++quiet;
                if (busy) {
                    quiet = 0;
                    rested = clock::now();
                }
            }
        }
        for (int round = 0; round < 4; ++round) {
            while (browser.has_pending_load())
                browser.tick();
            browser.run_scripts();
            // A download is fetched on a thread of the manager's: waited for
            // (a few seconds at most), and what it changed taken up.
            // (One the script holds up is not waited for, unless it was
            // told to stop: then, until it has.)
            for (int waited = 0; waited < 2500 && browser.downloads_busy() && (downloads->held.load() == 0 || browser.downloads_stopping());
                 ++waited) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                browser.tick();
                browser.run_scripts();
            }
            while (browser.has_pending_load())
                browser.tick();
            // The window's own chooser reads folders on a thread: waited for.
            for (int waited = 0; waited < 2500 && browser.builtin_chooser_reading(); ++waited) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                browser.tick();
                browser.run_scripts();
            }
            // A notice's picture comes on the loader's threads: waited for
            // (a few seconds at most), as the reader waits for the notice.
            for (int waited = 0; waited < 2500 && browser.notices_coming(); ++waited) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                browser.tick();
                browser.run_scripts();
            }
            // What the notifier has to say is heard at a tick, and the
            // pages' answers to it run.
            for (int heard = 0; heard < 4 && notifier.has_events(); ++heard) {
                browser.tick();
                browser.run_scripts();
            }
            if (!browser.has_pending_load())
                break;
        }
        // The clock is the script's, faster than a video's pictures are
        // made: those due are waited for, as a --render does.
        browser.settle_video(3000);
    }

    std::filesystem::path resolve(std::string const& text) const
    {
        std::filesystem::path const path(text);
        return path.is_absolute() ? path : directory / path;
    }

    std::optional<net::Url> url_from(std::string const& text) const
    {
        if (std::optional<net::Url> const url = net::parse_url(text)) {
            std::string const& scheme = url->scheme;
            if (scheme == "http" || scheme == "https" || scheme == "data" || scheme == "about"
                || scheme == "file" || scheme == "view-source" || scheme == "chrome-extension" || scheme == "moz-extension")
                return url;
        }
        std::string generic = resolve(text).generic_string();
        if (!generic.starts_with("/"))
            generic = "/" + generic;
        return net::parse_url("file://" + generic);
    }

    void click(int x, int y, int button, platform::Modifiers modifiers = {})
    {
        browser.mouse_move(x, y);
        browser.mouse_down(x, y, button, modifiers);
        browser.mouse_up(x, y, button);
        settle();
    }

    void expect_equal(std::string const& what, std::string const& actual, std::string const& expected)
    {
        if (actual != expected)
            fail(what + ": expected \"" + expected + "\", got \"" + actual + "\"");
    }

    void run_line(std::string const& raw)
    {
        std::string const line = trim(raw);
        if (line.empty() || line[0] == '#')
            return;
        ++result.commands;
        // `in-panel <command>`: the command is for the extension's popup
        // that is open, in place of the tab in front — what it reads of
        // "the page" it reads of the popup's.
        if (line.starts_with("in-panel ")) {
            if (browser.extension_panel().empty())
                return fail("in-panel: no popup is open");
            struct Addressed {
                Browser& browser;
                ~Addressed() { browser.address_panel(false); }
            };
            browser.address_panel(true);
            Addressed const addressed { browser };
            --result.commands;
            run_line(line.substr(9));
            return;
        }
        // `in-side-panel <command>`: the same for the extension's side
        // panel that is open.
        if (line.starts_with("in-side-panel ")) {
            if (browser.side_panel().empty())
                return fail("in-side-panel: no side panel is open");
            struct Addressed {
                Browser& browser;
                ~Addressed() { browser.address_side_panel(false); }
            };
            browser.address_side_panel(true);
            Addressed const addressed { browser };
            --result.commands;
            run_line(line.substr(14));
            return;
        }
        std::size_t const space = line.find(' ');
        std::string const command = line.substr(0, space);
        std::string const argument = space == std::string::npos ? "" : trim(line.substr(space + 1));
        std::vector<std::string> const args = words(argument);

        auto const int_arg = [&](std::size_t index) -> std::optional<int> {
            return index < args.size() ? to_int(args[index]) : std::nullopt;
        };

        if (command == "open") {
            std::optional<net::Url> const url = url_from(argument);
            if (!url)
                return fail("open: not a URL: " + argument);
            browser.open(*url);
            settle();
        } else if (command == "navigate") {
            browser.navigate(argument);
            settle();
        } else if (command == "click" || command == "middle-click") {
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            if (!x || !y)
                return fail(command + ": needs x y");
            click(*x, *y, command == "click" ? 1 : 2);
        } else if (command == "click-text") {
            std::optional<std::pair<int, int>> const at = browser.find_text(argument);
            if (!at)
                return fail("click-text: no text run contains \"" + argument + "\"");
            click(at->first, at->second, 1);
        } else if (command == "click-label") {
            // `click-label <label>`: the center of the element whose aria-label it is.
            std::optional<Browser::Labeled> const at = browser.find_labeled(argument);
            if (!at)
                return fail("click-label: nothing on the page is labeled \"" + argument + "\"");
            click(at->x, at->y, 1);
        } else if (command == "assert-switch") {
            // `assert-switch <on|off> <label>`: which way the switch of that label is.
            std::size_t const gap = argument.find(' ');
            std::string const label = gap == std::string::npos ? std::string() : argument.substr(gap + 1);
            std::optional<Browser::Labeled> const at = browser.find_labeled(label);
            if (!at)
                return fail("assert-switch: nothing on the page is labeled \"" + label + "\"");
            expect_equal("assert-switch", at->checked == "true" ? "on" : at->checked == "false" ? "off" : "no switch", argument.substr(0, gap));
        } else if (command == "click-text-nth") {
            // `click-text-nth <n> <text>`: the nth run holding the text, from
            // 1, in the page's order — for a page that says a word more than once.
            auto const n = int_arg(0);
            std::size_t const gap = argument.find(' ');
            if (!n || *n < 1 || gap == std::string::npos)
                return fail("click-text-nth: needs n, from 1, and the text");
            std::string const wanted = argument.substr(gap + 1);
            std::optional<std::pair<int, int>> const at = browser.find_text(wanted, static_cast<std::size_t>(*n - 1));
            if (!at)
                return fail("click-text-nth: fewer than " + std::to_string(*n) + " text runs contain \"" + wanted + "\"");
            click(at->first, at->second, 1);
        } else if (command == "right-click" || command == "shift-right-click") {
            // `right-click <x> <y>`: the menu of what is there; with Shift,
            // the shell's menu whatever the page says.
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            if (!x || !y)
                return fail(command + ": needs x y");
            platform::Modifiers modifiers;
            modifiers.shift = command == "shift-right-click";
            click(*x, *y, 3, modifiers);
        } else if (command == "right-click-text" || command == "shift-right-click-text" || command == "ctrl-click-text"
            || command == "ctrl-shift-click-text") {
            std::optional<std::pair<int, int>> const at = browser.find_text(argument);
            if (!at)
                return fail(command + ": no text run contains \"" + argument + "\"");
            bool const left = command == "ctrl-click-text" || command == "ctrl-shift-click-text";
            platform::Modifiers modifiers;
            modifiers.shift = command == "shift-right-click-text" || command == "ctrl-shift-click-text";
            modifiers.ctrl = left;
            click(at->first, at->second, left ? 1 : 3, modifiers);
        } else if (command == "right-click-tab") {
            // `right-click-tab <index>`: the menu of that tab in the strip.
            auto const index = int_arg(0);
            ChromeLayout const chrome = browser.chrome_layout();
            if (!index || *index < 0 || static_cast<std::size_t>(*index) >= chrome.tabs.size())
                return fail("right-click-tab: no such tab");
            Rect const tab = chrome.tabs[static_cast<std::size_t>(*index)];
            click(tab.x + tab.width / 3, tab.y + tab.height / 2, 3);
        } else if (command == "right-click-address") {
            Rect const address = browser.chrome_layout().address;
            click(address.x + address.width / 2, address.y + address.height / 2, 3);
        } else if (command == "main-menu") {
            // `main-menu`: a click on the toolbar's menu button.
            Rect const button = browser.chrome_layout().menu_button;
            click(button.x + button.width / 2, button.y + button.height / 2, 1);
        } else if (command == "menu") {
            // `menu <label>`: chooses that item of the open menus, the
            // innermost first — it runs, or its submenu opens.
            if (!browser.choose_menu_item(argument))
                return fail("menu: no item \"" + argument + "\" can be chosen; the menu is \"" + browser.menu_text() + "\"");
            settle();
        } else if (command == "menu-hover") {
            // `menu-hover <level> <row>`: the pointer over that row of that
            // open menu, the outermost being 0.
            auto const level = int_arg(0);
            auto const row = int_arg(1);
            ChromeLayout const chrome = browser.chrome_layout();
            if (!level || !row || *level < 0 || *row < 0 || static_cast<std::size_t>(*level) >= chrome.menus.size()
                || static_cast<std::size_t>(*row) >= chrome.menus[static_cast<std::size_t>(*level)].rows.size())
                return fail("menu-hover: no such row of an open menu");
            Rect const at = chrome.menus[static_cast<std::size_t>(*level)].rows[static_cast<std::size_t>(*row)];
            browser.mouse_move(at.x + at.width / 2, at.y + at.height / 2);
        } else if (command == "menu-scroll-hover" || command == "menu-scroll-press") {
            // `menu-scroll-hover up|down`: the pointer onto that strip of
            // the innermost open menu, which scrolls it as time goes by;
            // `menu-scroll-press`: a press there.
            ChromeLayout const chrome = browser.chrome_layout();
            if (chrome.menus.empty() || chrome.menus.back().scroll_up.is_empty() || (argument != "up" && argument != "down"))
                return fail(command + ": needs up or down, and an open menu that is scrolled");
            Rect const at = argument == "up" ? chrome.menus.back().scroll_up : chrome.menus.back().scroll_down;
            browser.mouse_move(at.x + at.width / 2, at.y + at.height / 2);
            if (command == "menu-scroll-press") {
                browser.mouse_down(at.x + at.width / 2, at.y + at.height / 2, 1);
                browser.mouse_up(at.x + at.width / 2, at.y + at.height / 2, 1);
            }
            settle();
        } else if (command == "assert-menu-span") {
            // `assert-menu-span <first> .. <last>`: the first and the last
            // row the innermost open menu shows; `all` when it shows every
            // row it has and is not scrolled.
            ChromeLayout const chrome = browser.chrome_layout();
            std::vector<std::string> const labels = browser.menu_labels();
            std::string span = "no menu";
            if (!chrome.menus.empty()) {
                MenuBox const& box = chrome.menus.back();
                std::optional<std::size_t> first;
                std::size_t last = 0;
                for (std::size_t i = 0; i < box.rows.size() && i < labels.size(); ++i) {
                    if (box.rows[i].is_empty())
                        continue;
                    if (!first)
                        first = i;
                    last = i;
                }
                span = !first ? "nothing" : box.scroll_up.is_empty() && *first == 0 && last + 1 == labels.size() ? "all" : labels[*first] + " .. " + labels[last];
            }
            expect_equal("assert-menu-span", span, argument);
        } else if (command == "assert-menu-box") {
            // `assert-menu-box <x> <y> <width> <height>`: the innermost open menu's box.
            ChromeLayout const chrome = browser.chrome_layout();
            std::string box = "no menu";
            if (!chrome.menus.empty()) {
                Rect const at = chrome.menus.back().box;
                box = std::to_string(at.x) + " " + std::to_string(at.y) + " " + std::to_string(at.width) + " " + std::to_string(at.height);
            }
            expect_equal("assert-menu-box", box, argument);
        } else if (command == "menu-click") {
            // `menu-click <level> <row>`: a press on that row, as a reader's.
            auto const level = int_arg(0);
            auto const row = int_arg(1);
            ChromeLayout const chrome = browser.chrome_layout();
            if (!level || !row || *level < 0 || *row < 0 || static_cast<std::size_t>(*level) >= chrome.menus.size()
                || static_cast<std::size_t>(*row) >= chrome.menus[static_cast<std::size_t>(*level)].rows.size())
                return fail("menu-click: no such row of an open menu");
            Rect const at = chrome.menus[static_cast<std::size_t>(*level)].rows[static_cast<std::size_t>(*row)];
            click(at.x + at.width / 2, at.y + at.height / 2, 1);
        } else if (command == "press") {
            // `press <x> <y> [<button>]` and, later, `release [<button>]`:
            // the two halves of a click, for a button held while the
            // pointer moves; the button is 1 when not given. The release
            // lands wherever the pointer was last moved to.
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            int const button = int_arg(2).value_or(1);
            if (!x || !y || button < 1 || button > 3)
                return fail("press: needs x y and a button from 1 to 3");
            browser.mouse_move(*x, *y);
            browser.mouse_down(*x, *y, button);
            settle();
        } else if (command == "release") {
            int const button = int_arg(0).value_or(1);
            if (button < 1 || button > 3)
                return fail("release: the button is 1, 2 or 3");
            browser.mouse_up(0, 0, button); // the shell knows where the pointer is
            settle();
        } else if (command == "assert-menu") {
            // `assert-menu <items>`: the innermost open menu, as
            // Browser::menu_text writes it; nothing when none is open.
            expect_equal("assert-menu", browser.menu_text(), argument);
        } else if (command == "assert-menus") {
            // `assert-menus <count>`: how many menus are open, submenus counted.
            auto const count = int_arg(0);
            if (!count)
                return fail("assert-menus: needs a count");
            expect_equal("assert-menus", std::to_string(browser.chrome_layout().menus.size()), std::to_string(*count));
        } else if (command == "assert-clipboard") {
            // `assert-clipboard <text>`: what the process's clipboard holds.
            expect_equal("assert-clipboard", platform::read_clipboard_text().value_or(""), argument);
        } else if (command == "assert-clipboard-html") {
            // `assert-clipboard-html <markup>`: the clipboard's text/html.
            std::optional<platform::ClipboardContent> const content = platform::read_clipboard();
            expect_equal("assert-clipboard-html", content ? content->html : std::string(), argument);
        } else if (command == "set-clipboard") {
            platform::write_clipboard_text(argument);
        } else if (command == "set-clipboard-picture") {
            // `set-clipboard-picture <png>`: a picture on the clipboard, as
            // a screenshot puts one there (no text with it).
            std::ifstream file(resolve(argument), std::ios::binary);
            std::vector<std::uint8_t> const bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            if (bytes.empty())
                return fail("set-clipboard-picture: cannot read " + argument);
            platform::write_clipboard(platform::ClipboardContent { {}, {}, bytes });
        } else if (command == "move") {
            // `move <x> <y>`: the pointer goes there, and the page hears it
            // (the boundary and move events) before the next step.
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            if (!x || !y)
                return fail("move: needs x y");
            browser.mouse_move(*x, *y);
            settle();
        } else if (command == "wheel") {
            auto const notches = int_arg(0);
            if (!notches)
                return fail("wheel: needs a notch count");
            Rect const content = browser.chrome_layout().content;
            browser.wheel(content.x + content.width / 2, content.y + content.height / 2, *notches);
        } else if (command == "wheel-at") {
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            auto const notches = int_arg(2);
            if (!x || !y || !notches)
                return fail("wheel-at: needs x y notches");
            browser.wheel(*x, *y, *notches);
        } else if (command == "scroll-pixels") {
            // `scroll-pixels <dy>`: the content moves by that many device px
            // at the content's center, as a finger's drag moves it.
            auto const dy = int_arg(0);
            if (!dy)
                return fail("scroll-pixels: needs a pixel count");
            Rect const content = browser.chrome_layout().content;
            browser.scroll_pixels(content.x + content.width / 2, content.y + content.height / 2, 0, *dy);
        } else if (command == "preedit") {
            // `preedit <text>`: an input method's composing text at the
            // caret, as the window would relay it; no text clears it.
            browser.preedit(argument);
        } else if (command == "commit") {
            // `commit <text>`: what an input method committed, whole, as
            // the window would relay it.
            browser.commit_text(argument);
        } else if (command == "assert-text-input") {
            // `assert-text-input on|off`: whether a field has the caret an
            // input method would be told about.
            expect_equal("assert-text-input", browser.text_input_area() ? "on" : "off", argument);
        } else if (command == "window-controls") {
            // `window-controls on|off`: the frame is the shell's to draw, as
            // on a compositor without server-side decorations.
            if (argument != "on" && argument != "off")
                return fail("window-controls: on or off");
            browser.set_window_controls(argument == "on");
        } else if (command == "bookmark-page") {
            // `bookmark-page`: Ctrl+D — the page in front onto the bar, or its
            // bookmark taken away. (What it says at the page's foot is the
            // page's to say: waited for, where the page has its own thread.)
            browser.bookmark_page();
            settle();
        } else if (command == "assert-bookmarks-bar") {
            // `assert-bookmarks-bar A | [Folder] | »`: the bar as it is shown,
            // left to right; nothing after the verb when it is not shown.
            std::string shown;
            for (std::string const& title : browser.bookmarks_bar_titles())
                shown += (shown.empty() ? "" : " | ") + title;
            expect_equal("assert-bookmarks-bar", shown, argument);
        } else if (command == "assert-bookmarks") {
            // `assert-bookmarks A | [Folder: B | C] | - ; D`: every bookmark
            // in order, the bar's and after the ; the others.
            expect_equal("assert-bookmarks", browser.bookmarks_text(), argument);
        } else if (command == "assert-carry") {
            // `assert-carry bar 2`: where the bookmark the pointer carries
            // would be put (Browser::bookmark_carry_text); nothing after the
            // verb when nothing is carried.
            expect_equal("assert-carry", browser.bookmark_carry_text(), argument);
        } else if (command == "bar-press" || command == "bar-ctrl-press" || command == "bar-move") {
            // `bar-press <n> [<percent>]`: the left button down on the
            // bookmarks bar's nth thing, from 1 (one past the last shown is
            // the chevrons), that far across it (its middle when not said);
            // `bar-ctrl-press` with Ctrl held; `bar-move` moves the pointer
            // there with whatever is held still held. `release` lets go.
            auto const n = int_arg(0);
            auto const percent = args.size() > 1 ? int_arg(1) : std::optional<int> { 50 };
            if (!n || *n < 1 || !percent)
                return fail(command + ": needs the place on the bar, from 1, and maybe a percentage across it");
            ChromeLayout const chrome = browser.chrome_layout();
            std::size_t const index = static_cast<std::size_t>(*n - 1);
            bool const chevrons = index == chrome.bookmark_items.size() && !chrome.bookmarks_overflow.is_empty();
            if (index >= chrome.bookmark_items.size() && !chevrons)
                return fail(command + ": the bar shows no such bookmark");
            Rect const& at = chevrons ? chrome.bookmarks_overflow : chrome.bookmark_items[index];
            int const x = at.x + (at.width - 1) * *percent / 100;
            int const y = at.y + at.height / 2;
            browser.mouse_move(x, y);
            if (command != "bar-move") {
                platform::Modifiers held;
                held.ctrl = command == "bar-ctrl-press";
                browser.mouse_down(x, y, 1, held);
            }
            settle();
        } else if (command == "menu-press" || command == "menu-move") {
            // `menu-press <level> <row> [<percent>]`: the left button down on
            // that row of that open menu, that far down it (its middle when
            // not said); `menu-move` moves the pointer there.
            auto const level = int_arg(0);
            auto const row = int_arg(1);
            auto const percent = args.size() > 2 ? int_arg(2) : std::optional<int> { 50 };
            ChromeLayout const chrome = browser.chrome_layout();
            if (!level || !row || !percent || *level < 0 || *row < 0 || static_cast<std::size_t>(*level) >= chrome.menus.size()
                || static_cast<std::size_t>(*row) >= chrome.menus[static_cast<std::size_t>(*level)].rows.size())
                return fail(command + ": no such row of an open menu");
            Rect const at = chrome.menus[static_cast<std::size_t>(*level)].rows[static_cast<std::size_t>(*row)];
            int const x = at.x + at.width / 2;
            int const y = at.y + (at.height - 1) * *percent / 100;
            browser.mouse_move(x, y);
            if (command == "menu-press")
                browser.mouse_down(x, y, 1);
            settle();
        } else if (command == "ctrl-press") {
            // `ctrl-press <x> <y>`: the left button down there with Ctrl
            // held; `release` lets it go.
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            if (!x || !y)
                return fail("ctrl-press: needs x y");
            platform::Modifiers held;
            held.ctrl = true;
            browser.mouse_move(*x, *y);
            browser.mouse_down(*x, *y, 1, held);
            settle();
        } else if (command == "assert-bookmarks-bar-widths") {
            // `assert-bookmarks-bar-widths 160 | 28 | 7`: how wide each
            // thing on the bar is, left to right, in pixels.
            std::string shown;
            for (int const width : browser.bookmarks_bar_widths())
                shown += (shown.empty() ? "" : " | ") + std::to_string(width);
            expect_equal("assert-bookmarks-bar-widths", shown, argument);
        } else if (command == "press-bookmark" || command == "middle-press-bookmark" || command == "right-press-bookmark") {
            // `press-bookmark <n>`: a press on the bar's nth bookmark, from 1;
            // one past the last shown is the chevrons.
            auto const n = int_arg(0);
            if (!n || *n < 1)
                return fail(command + ": needs the bookmark's place on the bar, from 1");
            ChromeLayout const chrome = browser.chrome_layout();
            std::size_t const index = static_cast<std::size_t>(*n - 1);
            bool const chevrons = index == chrome.bookmark_items.size() && !chrome.bookmarks_overflow.is_empty();
            if (index >= chrome.bookmark_items.size() && !chevrons)
                return fail(command + ": the bar shows no such bookmark");
            Rect const& at = chevrons ? chrome.bookmarks_overflow : chrome.bookmark_items[index];
            click(at.x + at.width / 2, at.y + at.height / 2, command == "press-bookmark" ? 1 : command == "middle-press-bookmark" ? 2 : 3);
        } else if (command == "import-bookmarks") {
            // `import-bookmarks <file>`: a bookmarks file of another browser,
            // named relative to the script.
            std::ifstream file(resolve(argument), std::ios::binary);
            if (!file)
                return fail("import-bookmarks: cannot read " + argument);
            std::string const html((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            browser.import_bookmarks_html(html);
        } else if (command == "downloads-folder") {
            // `downloads-folder`: what the shell saves goes into a folder of
            // the system's temporary ones, emptied first — a script that
            // writes a file finds the folder the same every time it runs.
            std::filesystem::path const folder = folder_of_its_own("downloads");
            std::error_code error;
            std::filesystem::remove_all(folder, error);
            std::filesystem::create_directories(folder, error);
            browser.set_downloads_directory(folder.string());
        } else if (command == "assert-download") {
            // `assert-download <file> <min bytes> [<ending>]`: the file is in
            // the downloads folder, at least that large, and ends with the
            // text (a PDF's "%%EOF", with its final newline allowed).
            // (A name with a space in it goes in "quotes".)
            std::istringstream words(argument);
            std::string name;
            long long min_bytes = 0;
            std::string ending;
            if (argument.starts_with('"')) {
                words.get();
                std::getline(words, name, '"');
            } else {
                words >> name;
            }
            words >> min_bytes;
            std::getline(words >> std::ws, ending);
            std::filesystem::path const folder = folder_of_its_own("downloads");
            std::ifstream file(folder / name, std::ios::binary);
            if (!file)
                return fail("assert-download: no " + name + " in the downloads folder");
            std::string const bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            if (static_cast<long long>(bytes.size()) < min_bytes)
                return fail("assert-download: " + name + " is " + std::to_string(bytes.size()) + " bytes, expected at least " + std::to_string(min_bytes));
            std::string trimmed = bytes;
            while (!trimmed.empty() && (trimmed.back() == '\n' || trimmed.back() == '\r'))
                trimmed.pop_back();
            if (!ending.empty() && !trimmed.ends_with(ending))
                return fail("assert-download: " + name + " does not end with \"" + ending + "\"");
        } else if (command == "storage-folder") {
            // `storage-folder`: the pages' IndexedDB databases are written
            // under a folder of the system's temporary ones, as the window
            // writes them under the profile's storage folder.
            std::filesystem::path const folder = folder_of_its_own("storage");
            std::error_code error;
            std::filesystem::remove_all(folder, error);
            std::filesystem::create_directories(folder, error);
            browser.set_storage_directory(folder.string());
        } else if (command == "storage-restart") {
            // `storage-restart`: the databases held in memory are let go, so
            // that the next page to open one reads it back from its file, as
            // a second run of the shell on the same profile would.
            browser.forget_indexed_db();
        } else if (command == "bookmark-sources-home") {
            // `bookmark-sources-home <folder>`: the home folder other
            // browsers' bookmarks are looked for under, named relative to the
            // script — a made-up one: a script never reads the reader's own.
            browser.set_bookmark_sources_home(resolve(argument).string());
        } else if (command == "bookmark-backups") {
            // `bookmark-backups [<folder>]`: the shell is given a folder for
            // the dated copies of the bookmarks, as the window gives it the
            // profile's — one of the system's temporary ones, emptied first,
            // then filled with the files of the folder named, if one is.
            std::filesystem::path const folder = folder_of_its_own("bookmark-backups");
            std::error_code error;
            std::filesystem::remove_all(folder, error);
            std::filesystem::create_directories(folder, error);
            if (!argument.empty()) {
                std::filesystem::directory_iterator it(resolve(argument), error);
                if (error)
                    return fail("bookmark-backups: cannot read " + argument);
                for (std::filesystem::directory_iterator const end; it != end; it.increment(error)) {
                    if (error)
                        break;
                    std::filesystem::copy_file(it->path(), folder / it->path().filename(), error);
                }
            }
            browser.set_bookmark_backups_directory(folder.string());
        } else if (command == "window-visible") {
            // `window-visible on|off`: whether any of the window can be seen,
            // as a compositor says of one that is minimized or covered.
            if (argument != "on" && argument != "off")
                return fail("window-visible: on or off");
            browser.set_window_visible(argument == "on");
        } else if (command == "window-active") {
            // `window-active on|off`: whether the window is the one in
            // front, as the system would say when another takes its place.
            if (argument != "on" && argument != "off")
                return fail("window-active: on or off");
            browser.set_window_active(argument == "on");
        } else if (command == "newer-release") {
            // `newer-release [<version>]`: what the daily update check would
            // have been told (ui/UpdateCheck.h) — that release is out, or,
            // with no version, that none later than this build is. A script
            // reaches no server, so it says the answer itself.
            // `newer-release <version> waits`: and it has been fetched and
            // checked, and installs at the next start.
            // `newer-release <version> installs`: this build replaces
            // itself, and that release is still on its way.
            bool const waits = args.size() == 2 && args[1] == "waits";
            bool const installs = waits || (args.size() == 2 && args[1] == "installs");
            browser.set_update_notice(args.empty() ? std::string() : args[0], true, waits, installs);
        } else if (command == "import-theme") {
            // `import-theme <path>`: a Firefox or Chrome theme — its folder,
            // its .xpi, its .crx, named relative to the script — converted
            // and put on, as one dropped into the profile's themes folder
            // is. The conversion goes into a folder of the system's
            // temporary ones.
            std::vector<std::string> problems;
            std::optional<ImportedTheme> const imported = import_browser_theme_from(resolve(argument).string(), &problems);
            std::filesystem::path const into = folder_of_its_own("imported-themes");
            std::optional<std::string> const written
                = imported ? write_imported_theme(*imported, into.string(), &problems) : std::nullopt;
            std::optional<Theme> const theme = written ? Theme::load(*written, &problems) : std::nullopt;
            if (!theme || !problems.empty()) {
                std::string said;
                for (std::string const& problem : problems)
                    said += " " + problem + ";";
                return fail("import-theme: " + argument + " was not converted:" + said);
            }
            browser.set_theme(*theme);
        } else if (command == "themes-folder") {
            // `themes-folder`: the shell is given a themes folder of the
            // reader's own, as the window gives it the profile's — a folder
            // of the system's temporary ones, emptied first — so that a
            // theme a script downloads is converted and put on.
            std::filesystem::path const folder = folder_of_its_own("themes");
            std::error_code error;
            std::filesystem::remove_all(folder, error);
            std::filesystem::create_directories(folder, error);
            browser.set_user_themes_directory(folder.string());
        } else if (command == "download-bars-folder") {
            // `download-bars-folder [<file>...]`: the shell is given a profile
            // folder — one of the system's temporary ones, emptied first —
            // whose download-bars folder holds these files of the test's.
            std::filesystem::path const folder = folder_of_its_own("download-bars");
            std::error_code error;
            std::filesystem::remove_all(folder, error);
            std::filesystem::create_directories(folder / "download-bars", error);
            for (std::string const& name : args) {
                std::filesystem::path const from = resolve(name);
                std::filesystem::copy_file(from, folder / "download-bars" / from.filename(), error);
                if (error)
                    return fail("download-bars-folder: cannot copy " + name);
            }
            browser.set_profile_folder(folder.string());
        } else if (command == "time-source") {
            // `time-source <unix seconds> <minutes east of UTC>`: the moment
            // it is in the world, and the reader's own zone as an offset,
            // for what reads either (the new-tab page's clocks for other
            // places). It stands still, as the new-tab page's own time does.
            auto const moment = args.size() > 0 ? std::optional<long long>(std::atoll(args[0].c_str())) : std::nullopt;
            auto const east = int_arg(1);
            if (!moment || *moment <= 0 || !east)
                return fail("time-source: needs unix seconds and minutes east of UTC");
            browser.set_time_source([at = static_cast<std::int64_t>(*moment)] { return at; },
                [offset = static_cast<std::int64_t>(*east) * 60](std::int64_t when) {
                    std::int64_t const local = when + offset;
                    std::int64_t days = local / 86400;
                    std::int64_t second = local % 86400;
                    if (second < 0) {
                        second += 86400;
                        --days;
                    }
                    // (Days to a date: the civil-from-days arithmetic.)
                    std::int64_t const z = days + 719468;
                    std::int64_t const era = (z >= 0 ? z : z - 146096) / 146097;
                    std::int64_t const doe = z - era * 146097;
                    std::int64_t const yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
                    std::int64_t const doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
                    std::int64_t const mp = (5 * doy + 2) / 153;
                    WallTime time;
                    time.day = static_cast<int>(doy - (153 * mp + 2) / 5 + 1);
                    time.month = static_cast<int>(mp < 10 ? mp + 3 : mp - 9);
                    time.year = static_cast<int>(yoe + era * 400 + (time.month <= 2 ? 1 : 0));
                    time.weekday = static_cast<int>(((days % 7) + 11) % 7);
                    time.hour = static_cast<int>(second / 3600);
                    time.minute = static_cast<int>(second % 3600 / 60);
                    time.second = static_cast<int>(second % 60);
                    return time;
                });
            // A page on a thread of its own is told, and has heard, before
            // the script goes on: its timers must not find the clock moved
            // by the next step and this time still the old one.
            if (browser.page_threads())
                settle();
        } else if (command == "wallpapers-folder") {
            // `wallpapers-folder <folder>`: the shell is given a folder of
            // Sashfold's own wallpapers, as the window gives it the one
            // that ships; with no folder, none again.
            browser.set_wallpapers_directory(argument.empty() ? std::string() : resolve(argument).lexically_normal().string());
        } else if (command == "weather-folder") {
            // `weather-folder <folder>`: the pictures for the new-tab page's
            // weather, as the window gives them.
            browser.set_weather_directory(argument.empty() ? std::string() : resolve(argument).lexically_normal().string());
        } else if (command == "assert-weather-question") {
            // `assert-weather-question <part of its address>` (or `none`):
            // what the weather would have the host ask, which it is then
            // taken to have asked.
            std::string const asked = browser.take_weather_question().value_or("none");
            if (argument == "none" ? asked != "none" : asked.find(argument) == std::string::npos)
                fail("assert-weather-question: the question is " + asked);
        } else if (command == "weather-answer") {
            // `weather-answer [<file>]`: the answer comes; with no file, the
            // question failed.
            std::optional<std::string> body;
            if (!argument.empty()) {
                std::ifstream in(resolve(argument), std::ios::binary);
                if (!in)
                    return fail("weather-answer: cannot read " + argument);
                body.emplace(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            browser.answer_weather(std::move(body));
            settle();
        } else if (command == "extensions-folder") {
            // `extensions-folder`: the shell is given a folder to keep the
            // reader's extensions in, as the window gives it the profile's —
            // one of the system's temporary ones that is this run's alone
            // (two scripts may run side by side), emptied first and taken
            // away again when the program ends.
            struct Folders {
                std::vector<std::filesystem::path> made;
                ~Folders()
                {
                    std::error_code gone;
                    for (std::filesystem::path const& folder : made)
                        std::filesystem::remove_all(folder, gone);
                }
            };
            static Folders folders;
            // (Named once a program, by a number no other run has.)
            static std::string const name = [] {
                std::uint8_t bytes[6] = {};
                platform::fill_random(bytes);
                static constexpr char digits[] = "0123456789abcdef";
                std::string made = "sashfold-script-extensions-";
                for (std::uint8_t const byte : bytes) {
                    made.push_back(digits[byte >> 4]);
                    made.push_back(digits[byte & 0x0F]);
                }
                return made;
            }();
            std::filesystem::path const folder = std::filesystem::temp_directory_path() / name;
            std::error_code error;
            std::filesystem::remove_all(folder, error);
            std::filesystem::create_directories(folder, error);
            if (std::find(folders.made.begin(), folders.made.end(), folder) == folders.made.end())
                folders.made.push_back(folder);
            browser.set_extensions_directory(folder.string());
        } else if (command == "offer-extension") {
            // `offer-extension <path>`: the address the file chooser's answer
            // becomes — the package is looked at, and the reader is asked.
            std::optional<net::Url> const url = net::parse_url(addons_install_address(resolve(argument).string()));
            if (!url)
                return fail("offer-extension: not a path: " + argument);
            browser.open(*url);
            settle();
        } else if (command == "extension-stores") {
            // `extension-stores <folder>`: the two stores are answered from a
            // folder of the test's: Mozilla's catalog by
            // <folder>/catalog-<slug>.json, Chrome's packages by <folder>/<id>.crx.
            std::string where = resolve(argument).generic_string();
            if (!where.starts_with("/"))
                where = "/" + where;
            browser.extension_store()->set_sources("file://" + where + "/catalog-%s.json", "file://" + where + "/");
        } else if (command == "assert-extension-buttons") {
            // `assert-extension-buttons <titles>`: the extensions' buttons on
            // the toolbar, each by its title — its badge after it in
            // brackets — joined by " | "; nothing for none.
            if (browser.extension_buttons() != argument)
                fail("assert-extension-buttons: the toolbar has \"" + browser.extension_buttons() + "\", expected \"" + argument + "\"");
        } else if (command == "assert-panel") {
            // `assert-panel <words>`: the extension's popup that is open, as
            // Browser::extension_panel says it; `assert-panel` alone: none.
            expect_equal("assert-panel", browser.extension_panel(), argument);
        } else if (command == "assert-side-panel") {
            // `assert-side-panel <words>`: the extension's side panel that
            // is open, as Browser::side_panel says it; alone: none.
            expect_equal("assert-side-panel", browser.side_panel(), argument);
        } else if (command == "side-panel") {
            // `side-panel <n>`: the side panel of the nth button's
            // extension opened, or closed when it is the one open.
            auto const index = int_arg(0);
            if (!index || *index < 0)
                return fail("side-panel: needs an index");
            if (!browser.toggle_side_panel(static_cast<std::size_t>(*index)))
                return fail("side-panel: that extension has no side panel");
            settle();
        } else if (command == "press-extension") {
            // `press-extension <n>`: the nth of those buttons pressed, from 0.
            auto const index = int_arg(0);
            if (!index || *index < 0)
                return fail("press-extension: needs an index");
            browser.press_extension_button(static_cast<std::size_t>(*index));
            settle();
        } else if (command == "install-extension") {
            // `install-extension <path>`: the tab is sent to the address the
            // add-ons page has for installing a folder, an .xpi or a .crx,
            // named relative to the script — the address the file chooser's
            // answer becomes. It installs only where that page is the one
            // in the tab, as any act of the page's.
            // (With the asking passed over; `offer-extension` stops at it.)
            std::optional<net::Url> const url = net::parse_url(addons_install_address(resolve(argument).string()) + "&sure=1");
            if (!url)
                return fail("install-extension: not a path: " + argument);
            browser.open(*url);
            settle();
        } else if (command == "extension-tests") {
            // `extension-tests <file>`: extensions have the test API from
            // here on (browser.test), and each thing one says through it is
            // a line of the file: {"extension":"<id>","said":{…}}. (`-` for
            // no file: the lines are for assert-test-said.)
            auto lines = std::make_shared<TestLines>();
            if (argument != "-") {
                lines->file.open(resolve(argument), std::ios::binary | std::ios::trunc);
                if (!lines->file)
                    return fail("extension-tests: cannot write " + argument);
            }
            test_lines = lines;
            browser.extension_store()->set_test_listener([lines](std::string const& id, std::string const& json) {
                lines->say("{\"extension\":" + ext::json_quoted(id) + ",\"said\":" + json + "}");
            });
        } else if (command == "test-extension") {
            // `test-extension <private|normal> <path>`: a folder or package
            // installed as it is, no page asked and no tab taken for it;
            // a line of the tests' file says how it went.
            if (!test_lines || args.size() < 2)
                return fail("test-extension: after extension-tests, with private or normal and a path");
            std::string const path = resolve(argument.substr(argument.find(' ') + 1)).string();
            std::vector<std::string> problems;
            std::shared_ptr<ext::Store> const store = browser.extension_store();
            std::int64_t const now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            std::optional<std::string> const id = store->install(path, now, &problems);
            if (id && args[0] == "private")
                store->set_private_allowed(*id, true);
            std::optional<ext::Installed> const installed = id ? store->find(*id) : std::nullopt;
            std::string words;
            for (std::string const& problem : problems)
                words += (words.empty() ? "" : ",") + ext::json_quoted(problem);
            test_lines->say("{\"installed\":" + ext::json_quoted(path) + ",\"id\":" + (installed ? ext::json_quoted(installed->id) : "null") + ",\"base\":"
                + (installed ? ext::json_quoted(installed->base_address()) : "null") + ",\"problems\":[" + words + "]}");
        } else if (command == "assert-test-said" || command == "assert-test-unsaid") {
            // Whether a line said since `extension-tests` has this text in it.
            if (!test_lines)
                return fail(command + ": after extension-tests");
            std::lock_guard<std::mutex> const hold(test_lines->lock);
            if ((test_lines->said.find(argument) != std::string::npos) != (command == "assert-test-said"))
                fail(command + ": \"" + argument + "\" in:\n" + test_lines->said);
        } else if (command == "test-extension-state") {
            // `test-extension-state <on|off|remove> <id>`
            std::string const id = argument.substr(std::min(argument.size(), argument.find(' ') + 1));
            std::shared_ptr<ext::Store> const store = browser.extension_store();
            bool const done = args.size() < 2 ? false : args[0] == "remove" ? store->remove(id) : store->set_enabled(id, args[0] == "on");
            if (!done)
                return fail("test-extension-state: " + argument);
        } else if (command == "test-extension-message") {
            // `test-extension-message <id> <arguments as a JSON array>`:
            // heard by the extension's scripts as test.onMessage.
            std::size_t const gap = argument.find(' ');
            if (gap == std::string::npos)
                return fail("test-extension-message: needs an id and arguments");
            browser.extension_store()->bus().post_all(argument.substr(0, gap),
                "{\"type\":\"event\",\"name\":\"test.onMessage\",\"args\":" + argument.substr(gap + 1) + "}");
        } else if (command == "page-answer") {
            // `page-answer <name> <source>`: the source run in the page, and
            // what it comes to — a promise's outcome — a line of the tests'
            // file: {"page":"<name>","answer":…}.
            std::size_t const gap = argument.find(' ');
            if (!test_lines || gap == std::string::npos)
                return fail("page-answer: after extension-tests, with a name and a source");
            std::string const name = argument.substr(0, gap);
            // (`@<file>` for one of many lines.)
            std::string source = argument.substr(gap + 1);
            if (source.starts_with("@")) {
                std::ifstream in(resolve(source.substr(1)), std::ios::binary);
                source.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            if (!browser.run_page_script(source, [lines = test_lines, name](std::string const& json) {
                    lines->say("{\"page\":" + ext::json_quoted(name) + ",\"answer\":" + json + "}");
                }))
                test_lines->say("{\"page\":" + ext::json_quoted(name) + ",\"answer\":{\"error\":\"the page has no realm\"}}");
        } else if (command == "themes-gallery") {
            // `themes-gallery <file>`: about:themes reads Firefox's themes
            // from this file, named relative to the script, in the place of
            // the add-ons site's catalogue — a script never asks the network.
            std::optional<net::Url> const source = url_from(argument);
            if (!source)
                return fail("themes-gallery: not a file: " + argument);
            browser.set_theme_gallery_source(source->serialize());
        } else if (command == "assert-theme-problem") {
            // `assert-theme-problem none`, or `assert-theme-problem <text>`:
            // what the theme in use could not put on — a picture it names
            // that is not there — holds the text somewhere, or is nothing.
            std::string said;
            for (std::string const& problem : browser.theme_problems())
                said += problem + "\n";
            if (argument == "none" ? !said.empty() : said.find(argument) == std::string::npos)
                fail("assert-theme-problem: wanted " + argument + ", the theme says: " + (said.empty() ? "nothing" : said));
        } else if (command == "assert-page-site") {
            // `assert-page-site <site>`: whose the page shown is, in a run
            // where each site has pages of its own; `none` in any other.
            std::string const is = browser.page_site().value_or("none");
            if (is != argument)
                fail("assert-page-site: wanted " + argument + ", it is " + (is.empty() ? "nobody's yet" : is));
        } else if (command == "assert-processes") {
            // `assert-processes <n>`: how many the tabs' pages are in.
            expect_equal("assert-processes", std::to_string(browser.page_processes()), argument);
        } else if (command == "assert-framed-pages") {
            // `assert-framed-pages <n>`: how many pages there are that are
            // shown in frames of other pages (frames of other sites).
            expect_equal("assert-framed-pages", std::to_string(browser.framed_pages()), argument);
        } else if (command == "assert-page-given") {
            // `assert-page-given <address> <what>`: what the window gives the
            // page shown when it asks as that address ("Browser::given_as"),
            // or `nothing`.
            std::size_t const after = argument.find(' ');
            std::string const wanted = after == std::string::npos ? std::string() : argument.substr(after + 1);
            std::string const given = browser.given_as(argument.substr(0, after));
            if ((given.empty() ? "nothing" : given) != wanted)
                fail("assert-page-given: wanted " + wanted + ", it was given " + (given.empty() ? "nothing" : given));
        } else if (command == "page-pretends") {
            // `page-pretends <address>`: the page says that it is there.
            browser.pretend_to_be_at(argument);
        } else if (command == "assert-window-request") {
            // `assert-window-request <what>`: what the last press asked of
            // the window — none, move, minimize, maximize, close, or
            // resize-<edge> — and takes it.
            using Request = Browser::WindowRequest;
            char const* name = "none";
            switch (browser.take_window_request()) {
            case Request::None: name = "none"; break;
            case Request::Move: name = "move"; break;
            case Request::Minimize: name = "minimize"; break;
            case Request::ToggleMaximize: name = "maximize"; break;
            case Request::Close: name = "close"; break;
            case Request::ResizeTop: name = "resize-top"; break;
            case Request::ResizeBottom: name = "resize-bottom"; break;
            case Request::ResizeLeft: name = "resize-left"; break;
            case Request::ResizeRight: name = "resize-right"; break;
            case Request::ResizeTopLeft: name = "resize-top-left"; break;
            case Request::ResizeTopRight: name = "resize-top-right"; break;
            case Request::ResizeBottomLeft: name = "resize-bottom-left"; break;
            case Request::ResizeBottomRight: name = "resize-bottom-right"; break;
            case Request::EnterFullscreen: name = "fullscreen"; break;
            case Request::ExitFullscreen: name = "leave-fullscreen"; break;
            }
            expect_equal("assert-window-request", name, argument);
        } else if (command == "assert-box-scroll") {
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            auto const dx = int_arg(2);
            auto const dy = int_arg(3);
            if (!x || !y || !dx || !dy)
                return fail("assert-box-scroll: needs x y dx dy");
            auto const [at_x, at_y] = browser.box_scroll_at(*x, *y);
            expect_equal("assert-box-scroll", std::to_string(at_x) + " " + std::to_string(at_y),
                std::to_string(*dx) + " " + std::to_string(*dy));
        } else if (command == "type") {
            // `type "<text>"`: in quotes, the spaces at its ends are typed too.
            std::string const text = argument.size() >= 2 && argument.front() == '"' && argument.back() == '"'
                ? argument.substr(1, argument.size() - 2)
                : argument;
            for (char32_t const c : decode_utf8(text))
                browser.text_input(c);
            // (A page on a thread of its own has yet to take it.)
            if (browser.page_threads())
                settle();
        } else if (command == "key") {
            std::optional<KeyEvent> const key = parse_chord(argument);
            if (!key)
                return fail("key: unknown chord " + argument);
            browser.key_down(*key);
            settle();
        } else if (command == "back") {
            browser.back();
            settle();
        } else if (command == "forward") {
            browser.forward();
            settle();
        } else if (command == "reload") {
            browser.reload();
            settle();
        } else if (command == "begin") {
            // `begin <url|path>`: open without waiting for the load, which
            // is then under way until `settle`, or `stop` lets go of it.
            std::optional<net::Url> const url = url_from(argument);
            if (!url)
                return fail("begin: not a URL: " + argument);
            browser.open(*url);
        } else if (command == "settle") {
            settle();
        } else if (command == "stop") {
            browser.stop();
            settle();
        } else if (command == "pass") {
            // `pass <ms>`: the clock moves and the window's own clockwork
            // runs; no step of loading is taken.
            auto const ms = int_arg(0);
            if (!ms || *ms < 0)
                return fail("pass: needs a number of milliseconds");
            clock_ms += *ms;
            browser.run_scripts();
        } else if (command == "assert-suggestions") {
            // `assert-suggestions <typed> => <url> | <url>`: what history
            // would suggest for what has been typed, best first.
            // (Nothing after the arrow, for no suggestion: the line's end is
            // trimmed, so the arrow may be the last thing on it.)
            std::size_t const arrow = argument.find(" =>");
            if (arrow == std::string::npos)
                return fail("assert-suggestions <typed> => <url> | <url>");
            std::string const typed = argument.substr(0, arrow);
            std::string wanted = argument.substr(arrow + 3);
            if (wanted.starts_with(" "))
                wanted.erase(0, 1);
            expect_equal("assert-suggestions", browser.history_suggestions(typed), wanted);
        } else if (command == "assert-downloads") {
            // `assert-downloads <names>`: the list of downloads, latest
            // first, joined by " | "; one that failed in (parentheses).
            expect_equal("assert-downloads", browser.downloads(), argument);
        } else if (command == "press-downloads") {
            // `press-downloads`: a press on the toolbar's downloads button,
            // where it is drawn.
            Rect const button = browser.chrome_layout().downloads_button;
            if (button.is_empty())
                return fail("press-downloads: the toolbar has no downloads button");
            click(button.x + button.width / 2, button.y + button.height / 2, 1);
        } else if (command == "assert-downloads-panel") {
            // `assert-downloads-panel shut|open|by itself`: whether the
            // downloads button's panel is there, and who opened it.
            expect_equal("assert-downloads-panel", browser.downloads_panel_state(), argument);
        } else if (command == "assert-download-bar") {
            // `assert-download-bar <words>`: what the status bar along the
            // window's foot says while files are on their way, a part of it;
            // `none` while there is no such bar.
            std::string const said = browser.download_bar_text();
            if (said.find(argument) == std::string::npos)
                return fail("assert-download-bar: it says \"" + said + "\", expected \"" + argument + "\"");
        } else if (command == "press-download-bar") {
            Rect const bar = browser.chrome_layout().download_bar;
            if (bar.is_empty())
                return fail("press-download-bar: there is none");
            click(bar.x + bar.width / 2, bar.y + bar.height / 2, 1);
        } else if (command == "assert-downloads-rows") {
            // `assert-downloads-rows <rows>`: what the panel says, each row
            // "name: status", joined by " | ".
            expect_equal("assert-downloads-rows", browser.downloads_panel_text(), argument);
        } else if (command == "press-chrome") {
            // `press-chrome home|site`: a press on the toolbar's Home
            // button, or on the dot at the address bar's left end, where
            // each is drawn.
            ChromeLayout const layout = browser.chrome_layout();
            Rect const button = argument == "home" ? layout.home_button : argument == "site" ? layout.site_button : Rect {};
            if (argument != "home" && argument != "site")
                return fail("press-chrome home|site");
            if (button.is_empty())
                return fail("press-chrome: the toolbar shows no " + argument + " button now");
            click(button.x + button.width / 2, button.y + button.height / 2, 1);
        } else if (command == "assert-home-button") {
            // `assert-home-button shown|none`.
            expect_equal("assert-home-button", browser.chrome_layout().home_button.is_empty() ? "none" : "shown", argument);
        } else if (command == "assert-site-mark") {
            // `assert-site-mark none|secure|dot|Not secure`: what the
            // address bar says of the connection of the page in front — no
            // mark, the dot of a secure page, the dot of one that is not,
            // or that dot with the words.
            expect_equal("assert-site-mark", browser.site_mark_text(), argument);
        } else if (command == "assert-storage" || command == "assert-storage-lacks") {
            // `assert-storage <text>` / `assert-storage-lacks <text>`: what
            // the profile's storage.json would hold of what sites stored.
            bool const there = browser.storage_json().find(argument) != std::string::npos;
            if (there != (command == "assert-storage"))
                fail(command + ": \"" + argument + "\" is " + (there ? "" : "not ") + "in storage.json:\n" + browser.storage_json());
        } else if (command == "new-private-tab") {
            browser.new_private_tab();
        } else if (command == "assert-private") {
            // `assert-private yes|no`: whether the tab in front is a private one.
            expect_equal("assert-private", browser.tab_private(browser.active_tab()) ? "yes" : "no", argument);
        } else if (command == "assert-window-title") {
            expect_equal("assert-window-title", browser.window_title(), argument);
        } else if (command == "assert-downloads-button") {
            // `assert-downloads-button none|plain|news`: whether the toolbar
            // has the button, and whether it says a download has arrived
            // that the reader has not looked at.
            std::string const shown = browser.chrome_layout().downloads_button.is_empty() ? "none" : browser.downloads_news() ? "news" : "plain";
            expect_equal("assert-downloads-button", shown, argument);
        } else if (command == "assert-opened") {
            // `assert-opened open|show <end of the path>`: what the desktop
            // was last asked to do with a file; nothing after the verb for
            // nothing asked since the last such assertion.
            std::string const asked = std::exchange(*opened, std::string());
            if (argument.empty()) {
                expect_equal("assert-opened", asked, argument);
            } else {
                std::size_t const gap = argument.find(' ');
                std::string const how = argument.substr(0, gap);
                std::string const end = gap == std::string::npos ? std::string() : argument.substr(gap + 1);
                if (!asked.starts_with(how + " ") || !asked.ends_with(end))
                    fail("assert-opened: expected \"" + how + " â¦" + end + "\", got \"" + asked + "\"");
            }
        } else if (command == "downloads-hold") {
            // `downloads-hold <bytes>`: from here on a download waits once
            // that many of its bytes have arrived, until `downloads-release`
            // lets every download go on to its end (and none waits after).
            auto const bytes = int_arg(0);
            if (!bytes || *bytes <= 0)
                return fail("downloads-hold: needs a number of bytes");
            std::lock_guard<std::mutex> const lock(downloads->mutex);
            downloads->hold = static_cast<std::size_t>(*bytes);
        } else if (command == "downloads-release") {
            {
                std::lock_guard<std::mutex> const lock(downloads->mutex);
                downloads->hold = 0;
            }
            for (int waited = 0; waited < 2500 && downloads->held.load() != 0; ++waited)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            settle();
        } else if (command == "downloads-lose") {
            // `downloads-lose <n>`: the next n askings for a download's
            // bytes lose their connection where `downloads-hold` would have
            // made them wait.
            auto const count = int_arg(0);
            if (!count || *count < 0)
                return fail("downloads-lose: needs a count");
            std::lock_guard<std::mutex> const lock(downloads->mutex);
            downloads->lose = static_cast<int>(*count);
        } else if (command == "download-retries") {
            // `download-retries <n>`: how often a download that lost its
            // connection is tried again by itself (a script's wait between
            // tries is a millisecond).
            auto const count = int_arg(0);
            if (!count || *count < 0)
                return fail("download-retries: needs a count");
            browser.set_download_retries(static_cast<int>(*count), 1);
        } else if (command == "desktop-refuses") {
            // `desktop-refuses`: from here on the desktop does not take what
            // it is asked to open or show, as one with no service for it.
            *desktop_refuses = true;
        } else if (command == "assert-offers") {
            // `assert-offers <rows>`: what the address bar's list shows, each
            // row "kind: title — detail", the chosen one in [brackets],
            // joined by " | "; nothing while the list is shut.
            expect_equal("assert-offers", browser.address_suggestions(), argument);
        } else if (command == "assert-address-selected") {
            // `assert-address-selected <text>`: the part of the address
            // bar's text that is selected; nothing for none.
            auto const [from, to] = browser.address_selection();
            expect_equal("assert-address-selected", browser.address_text().substr(from, to - from), argument);
        } else if (command == "assert-search-engine") {
            expect_equal("assert-search-engine", browser.search_engine_name(), argument);
        } else if (command == "assert-zoom") {
            // `assert-zoom <percent>`: the level the page in front is at.
            auto const percent = int_arg(0);
            if (!percent)
                return fail("assert-zoom: needs a percentage");
            expect_equal("assert-zoom", std::to_string(browser.zoom_percent()), std::to_string(*percent));
        } else if (command == "ctrl-wheel-at") {
            // `ctrl-wheel-at <x> <y> <notches>`: the wheel with Ctrl held.
            auto const x = int_arg(0), y = int_arg(1), notches = int_arg(2);
            if (!x || !y || !notches)
                return fail("ctrl-wheel-at: needs x y notches");
            platform::Modifiers held;
            held.ctrl = true;
            browser.wheel(*x, *y, *notches, held);
            settle();
        } else if (command == "closing") {
            // What the host does as its window closes, before the profile is
            // written: what the settings have the browser forget goes.
            browser.clear_for_close();
            settle();
        } else if (command == "profile-save") {
            // `profile-save <name>` holds one of the profile's files as it
            // stands; `profile-restore <name>` reads it back, as the next
            // start would; `assert-profile-file <name> <text>` says what the
            // held text is to contain.
            held_profile_files[argument] = browser.profile_file(argument);
        } else if (command == "profile-load") {
            // `profile-load <name> <path>`: one of the profile's files read
            // from a file of the test's, as a start would read the profile's.
            if (args.size() != 2)
                return fail("profile-load <name> <path>");
            std::ifstream file(resolve(args[1]), std::ios::binary);
            if (!file)
                return fail("profile-load: cannot read " + args[1]);
            std::string const text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            if (!browser.restore_profile_file(args[0], text))
                return fail("profile-load: " + args[1] + " was not read as " + args[0]);
            settle();
        } else if (command == "profile-restore") {
            auto const held = held_profile_files.find(argument);
            if (held == held_profile_files.end())
                return fail("profile-restore: nothing was saved as " + argument);
            if (!browser.restore_profile_file(argument, held->second))
                return fail("profile-restore: " + argument + " was not read back");
            settle();
        } else if (command == "assert-profile-file" || command == "assert-profile-file-lacks") {
            if (args.size() < 2)
                return fail(command + " <name> <text>");
            std::string const wanted = argument.substr(argument.find(args[0]) + args[0].size() + 1);
            std::string const text = browser.profile_file(args[0]);
            bool const there = text.find(wanted) != std::string::npos;
            if (there != (command == "assert-profile-file"))
                fail(command + ": \"" + wanted + "\" is " + (there ? "" : "not ") + "in " + args[0] + ":\n" + text);
        } else if (command == "assert-loading") {
            // `assert-loading yes|no [<tab>]`: the tab in front, or the one numbered.
            if (args.empty() || (args[0] != "yes" && args[0] != "no"))
                return fail("assert-loading yes|no [<tab>]");
            auto const tab = args.size() > 1 ? int_arg(1) : std::optional<int> { static_cast<int>(browser.active_tab()) };
            if (!tab || *tab < 0)
                return fail("assert-loading: the tab is a number from 0");
            expect_equal("assert-loading", browser.tab_loading(static_cast<std::size_t>(*tab)) ? "yes" : "no", args[0]);
        } else if (command == "new-tab") {
            browser.new_tab_in(argument); // in the container named, the default when none
        } else if (command == "assert-container") {
            expect_equal("assert-container", browser.active_container(), argument);
        } else if (command == "palette") {
            browser.open_palette(argument);
        } else if (command == "assert-palette") {
            expect_equal("assert-palette", browser.palette_selection(), argument);
        } else if (command == "assert-theme") {
            expect_equal("assert-theme", browser.theme().name, argument);
        } else if (command == "close-tab") {
            std::optional<int> const index = int_arg(0);
            if (!args.empty() && (!index || *index < 0))
                return fail("close-tab: the index must be a non-negative number");
            browser.close_tab(index ? static_cast<std::size_t>(*index) : browser.active_tab());
        } else if (command == "select-tab") {
            auto const index = int_arg(0);
            if (!index || *index < 0)
                return fail("select-tab: needs an index");
            browser.select_tab(static_cast<std::size_t>(*index));
            settle(); // a restored tab fetches its page when shown
        } else if (command == "session-save") {
            held_session = browser.session_json();
            if (!argument.empty()) {
                std::ofstream file(resolve(argument), std::ios::binary);
                file << held_session;
                if (!file)
                    return fail("session-save: could not write " + argument);
            }
        } else if (command == "session-restore") {
            std::string session = held_session;
            if (!argument.empty()) {
                std::ifstream file(resolve(argument), std::ios::binary);
                if (!file)
                    return fail("session-restore: could not read " + argument);
                std::ostringstream text;
                text << file.rdbuf();
                session = std::move(text).str();
            }
            if (!browser.restore_session(session))
                return fail("session-restore: not a session");
            settle();
        } else if (command == "resize") {
            auto const width = int_arg(0);
            auto const height = int_arg(1);
            if (!width || !height)
                return fail("resize: needs width height");
            browser.resize(*width, *height);
            // The window's next frame, which is when the tab in front is
            // laid out for the size: what the script reads next is that.
            static_cast<void>(browser.frame());
        } else if (command == "resize-through") {
            // `resize-through <w> <h> [<w> <h> …]`: the sizes a window being
            // dragged goes through between two frames, each reported to the
            // shell as it comes, and then the one frame. However many there
            // are, the tab in front is laid out once — for the last — and
            // no other tab is laid out at all.
            if (args.empty() || args.size() % 2 != 0)
                return fail("resize-through: needs pairs of width height");
            for (std::size_t i = 0; i + 1 < args.size(); i += 2) {
                auto const width = int_arg(i);
                auto const height = int_arg(i + 1);
                if (!width || !height)
                    return fail("resize-through: needs pairs of width height");
                browser.resize(*width, *height);
            }
            static_cast<void>(browser.frame());
        } else if (command == "scale") {
            // `scale <factor>`: the display's device px per CSS px from here
            // on, as a window on a scaled display would report it.
            char* end = nullptr;
            double const factor = std::strtod(argument.c_str(), &end);
            if (argument.empty() || end == argument.c_str() || *end != '\0' || !(factor > 0))
                return fail("scale: needs a factor above zero");
            browser.set_scale(static_cast<float>(factor));
            static_cast<void>(browser.frame()); // the next frame, as after a resize
        } else if (command == "screenshot") {
            if (!write_file(resolve(argument), encode_png(browser.frame())))
                fail("screenshot: cannot write " + argument);
        } else if (command == "dump-dom" || command == "dump-layout") {
            // `dump-dom <file>`: the page's document as its scripts left it;
            // `dump-layout <file>`: its fragment tree, as --dump-layout
            // prints it — for whoever is writing a test to read what a page
            // built and where it put it.
            std::string const text = command == "dump-dom" ? browser.page_html() : browser.layout_text();
            if (!write_file(resolve(argument), std::vector<std::uint8_t>(text.begin(), text.end())))
                fail(command + ": cannot write " + argument);
        } else if (command == "assert-golden") {
            // `assert-golden <file> [x y width height]`: the window's picture,
            // or only that part of it — for a page whose address bar holds
            // the machine's own path (a file:// page), which no golden can.
            std::istringstream words(argument);
            std::string name;
            words >> name;
            int x = 0, y = 0, w = 0, h = 0;
            bool const cropped = static_cast<bool>(words >> x >> y >> w >> h);
            std::filesystem::path const golden = resolve(name);
            Bitmap const& whole = browser.frame();
            std::vector<std::uint8_t> actual;
            if (cropped) {
                if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > whole.width() || y + h > whole.height())
                    return fail("assert-golden: the part " + argument + " is not inside the window");
                std::vector<std::uint8_t> part(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4);
                for (int row = 0; row < h; ++row) {
                    auto const from = whole.pixels().begin()
                        + (static_cast<std::ptrdiff_t>(y + row) * whole.width() + x) * 4;
                    std::copy(from, from + static_cast<std::ptrdiff_t>(w) * 4,
                        part.begin() + static_cast<std::ptrdiff_t>(row) * w * 4);
                }
                actual = encode_png(Bitmap(w, h, std::move(part)));
            } else {
                actual = encode_png(whole);
            }
            if (update_goldens) {
                if (write_file(golden, actual))
                    out << "blessed " << golden.string() << " (" << actual.size() << " bytes)\n";
                else
                    fail("assert-golden: cannot write " + golden.string());
                return;
            }
            std::optional<std::vector<std::uint8_t>> const expected = read_file(golden);
            if (!expected)
                return fail("assert-golden: missing " + golden.string() + " (run with --update-goldens)");
            // A frame put together from layers is the golden to within the
            // rounding of what is laid over the page: one for each of the
            // few layers that can lie over a pixel.
            bool matches = *expected == actual;
            if (!matches && browser.layered()) {
                std::optional<Bitmap> const wanted = decode_png(*expected);
                std::optional<Bitmap> const got = decode_png(actual);
                if (wanted && got && wanted->width() == got->width() && wanted->height() == got->height()) {
                    int apart = 0;
                    PixelView const a = wanted->pixels();
                    PixelView const b = got->pixels();
                    for (std::size_t i = 0; i < a.size(); ++i)
                        apart = std::max(apart, std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i])));
                    matches = apart <= 3;
                }
            }
            if (!matches) {
                std::filesystem::path const actual_path
                    = std::filesystem::path("shell-actual") / golden.filename();
                write_file(actual_path, actual);
                fail("assert-golden: " + golden.filename().string()
                    + " differs; actual written to " + actual_path.string());
            }
        } else if (command == "assert-url") {
            net::Url const* const url = browser.current_url();
            expect_equal("assert-url", url ? url->serialize() : "", argument);
        } else if (command == "assert-address") {
            expect_equal("assert-address", browser.address_text(), argument);
        } else if (command == "assert-address-ends") {
            // The end of the address: a page opened from a file has the
            // machine's own path in front of it.
            if (!browser.address_text().ends_with(argument))
                fail("assert-address-ends: the address is \"" + browser.address_text() + "\", expected it to end with \""
                    + argument + "\"");
        } else if (command == "assert-title") {
            expect_equal("assert-title", browser.page_title(), argument);
        } else if (command == "assert-text") {
            if (browser.page_text().find(argument) == std::string::npos)
                fail("assert-text: page does not contain \"" + argument + "\"");
        } else if (command == "await-text") {
            // `await-text <text>`: the same, once the page has come to it by
            // the wall clock: what it does in turns of its own may take a
            // slow machine seconds. It fails after ten.
            auto const began = std::chrono::steady_clock::now();
            bool there = browser.page_text().find(argument) != std::string::npos;
            while (!there && std::chrono::steady_clock::now() - began < std::chrono::seconds(10)) {
                pass_by_the_wall(20, [] {});
                there = browser.page_text().find(argument) != std::string::npos;
            }
            if (!there)
                fail("await-text: page does not contain \"" + argument + "\"");
        } else if (command == "assert-no-text") {
            if (browser.page_text().find(argument) != std::string::npos)
                fail("assert-no-text: page contains \"" + argument + "\"");
        } else if (command == "assert-status") {
            if (browser.status_text().find(argument) == std::string::npos)
                fail("assert-status: status is \"" + browser.status_text() + "\", expected it to contain \""
                    + argument + "\"");
        } else if (command == "assert-tabs") {
            expect_equal("assert-tabs", std::to_string(browser.tab_count()), argument);
        } else if (command == "assert-tab-titles") {
            // `assert-tab-titles A | B | C`: every tab's title, in the
            // strip's order, the one in front in [brackets], a pinned one
            // with a ^ before it.
            std::string titles;
            for (std::size_t i = 0; i < browser.tab_count(); ++i) {
                if (i > 0)
                    titles += " | ";
                std::string const title = browser.tab_title(i);
                if (browser.tab_pinned(i))
                    titles += '^';
                titles += i == browser.active_tab() ? "[" + title + "]" : title;
            }
            expect_equal("assert-tab-titles", titles, argument);
        } else if (command == "assert-closed-tabs") {
            // `assert-closed-tabs <count>`: how many closed tabs could come back.
            expect_equal("assert-closed-tabs", std::to_string(browser.closed_tab_count()), argument);
        } else if (command == "duplicate-tab") {
            // `duplicate-tab [index]`: a copy beside the tab, the one in front unsaid.
            std::optional<int> const index = int_arg(0);
            if (!args.empty() && (!index || *index < 0))
                return fail("duplicate-tab: the index must be a non-negative number");
            browser.duplicate_tab(index ? static_cast<std::size_t>(*index) : browser.active_tab());
            settle();
        } else if (command == "assert-scroll") {
            expect_equal("assert-scroll", std::to_string(browser.scroll_y()), argument);
        } else if (command == "assert-scrolled") {
            if (browser.scroll_y() <= 0)
                fail("assert-scrolled: scroll offset is 0");
        } else if (command == "mark") {
            // The counters as they stand; the assertions below read what
            // the shell did since.
            marked = browser.profile();
        } else if (command == "assert-restyles") {
            expect_equal("assert-restyles", std::to_string(browser.profile().restyles - marked.restyles), argument);
        } else if (command == "assert-sheet-collections") {
            expect_equal("assert-sheet-collections",
                std::to_string(browser.profile().sheet_collections - marked.sheet_collections), argument);
        } else if (command == "assert-sheet-decodes") {
            expect_equal("assert-sheet-decodes", std::to_string(browser.profile().sheet_decodes - marked.sheet_decodes), argument);
        } else if (command == "assert-fonts-asked") {
            // The fonts the page's text has needed since the mark: of the
            // ones its sheets declare, the ones that were fetched.
            expect_equal("assert-fonts-asked", std::to_string(browser.profile().fonts_asked - marked.fonts_asked), argument);
        } else if (command == "assert-cursor") {
            // The pointer the window would show where the mouse is, by the
            // CSS cursor keyword nearest it.
            auto const name = [](platform::Cursor cursor) -> std::string {
                switch (cursor) {
                case platform::Cursor::Arrow: return "default";
                case platform::Cursor::Hand: return "pointer";
                case platform::Cursor::Text: return "text";
                case platform::Cursor::ResizeVertical: return "ns-resize";
                case platform::Cursor::ResizeHorizontal: return "ew-resize";
                case platform::Cursor::ResizeDiagonalDown: return "nwse-resize";
                case platform::Cursor::ResizeDiagonalUp: return "nesw-resize";
                case platform::Cursor::DragCopy: return "copy";
                case platform::Cursor::DragMove: return "move";
                case platform::Cursor::DragLink: return "alias";
                case platform::Cursor::NoDrop: return "no-drop";
                case platform::Cursor::None: return "none";
                case platform::Cursor::ContextMenu: return "context-menu";
                case platform::Cursor::Help: return "help";
                case platform::Cursor::Progress: return "progress";
                case platform::Cursor::Wait: return "wait";
                case platform::Cursor::Cell: return "cell";
                case platform::Cursor::Crosshair: return "crosshair";
                case platform::Cursor::VerticalText: return "vertical-text";
                case platform::Cursor::NotAllowed: return "not-allowed";
                case platform::Cursor::Grab: return "grab";
                case platform::Cursor::Grabbing: return "grabbing";
                case platform::Cursor::ResizeEast: return "e-resize";
                case platform::Cursor::ResizeNorth: return "n-resize";
                case platform::Cursor::ResizeNorthEast: return "ne-resize";
                case platform::Cursor::ResizeNorthWest: return "nw-resize";
                case platform::Cursor::ResizeSouth: return "s-resize";
                case platform::Cursor::ResizeSouthEast: return "se-resize";
                case platform::Cursor::ResizeSouthWest: return "sw-resize";
                case platform::Cursor::ResizeWest: return "w-resize";
                case platform::Cursor::ResizeColumn: return "col-resize";
                case platform::Cursor::ResizeRow: return "row-resize";
                case platform::Cursor::AllScroll: return "all-scroll";
                case platform::Cursor::ZoomIn: return "zoom-in";
                case platform::Cursor::ZoomOut: return "zoom-out";
                }
                return "?";
            };
            expect_equal("assert-cursor", name(browser.cursor()), argument);
        } else if (command == "assert-relayouts") {
            expect_equal("assert-relayouts", std::to_string(browser.profile().relayouts - marked.relayouts), argument);
        } else if (command == "assert-paints") {
            expect_equal("assert-paints", std::to_string(browser.profile().paints - marked.paints), argument);
        } else if (command == "assert-header-paints") {
            expect_equal("assert-header-paints", std::to_string(browser.profile().header_paints - marked.header_paints), argument);
        } else if (command == "assert-video-paints") {
            expect_equal("assert-video-paints", std::to_string(browser.profile().video_paints - marked.video_paints), argument);
        } else if (command == "assert-picture-frames") {
            // `assert-picture-frames <n>`: the frames the pages' animated
            // pictures took since the mark.
            expect_equal("assert-picture-frames", std::to_string(browser.profile().picture_frames - marked.picture_frames), argument);
        } else if (command == "require-video-hardware") {
            // What follows plays video on the machine's decoder (VP9's, or
            // H.264's with the argument "h264"); a machine without one (a
            // CI runner) stops here and says so.
            std::string why;
            bool const present = argument == "h264" ? media::H264Accelerator::open(why) != nullptr : media::Vp9Accelerator::open(why) != nullptr;
            if (!present) {
                out << "skipping the rest of " << stem << ": no video hardware (" << why << ")\n";
                skipping = true;
            }
        } else if (command == "assert-pictures") {
            expect_equal("assert-pictures", std::to_string(browser.pictures()), argument);
        } else if (command == "assert-pixel") {
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            std::optional<Color> const color = args.size() > 2 ? parse_theme_color(args[2]) : std::nullopt;
            if (!x || !y || !color)
                return fail("assert-pixel: needs x y #rrggbb");
            Color const actual = browser.frame().pixel(*x, *y);
            if (!(actual == *color)) {
                char text[16];
                std::snprintf(text, sizeof text, "#%02x%02x%02x%02x", actual.r, actual.g, actual.b, actual.a);
                fail("assert-pixel: (" + std::to_string(*x) + ", " + std::to_string(*y) + ") is " + text
                    + ", expected " + args[2]);
            }
        } else if (command == "assert-ink") {
            // `assert-ink <#rrggbb> <x> <y> <w> <h> <min> [<max>]`: how many
            // pixels of the box are that color, give or take the edge of a
            // glyph (each channel within 64), lies between min and max —
            // whether a glyph is in a cell, and none is outside it.
            std::optional<Color> const wanted = !args.empty() ? parse_theme_color(args[0]) : std::nullopt;
            auto const x = int_arg(1), y = int_arg(2), w = int_arg(3), h = int_arg(4), least = int_arg(5);
            if (!wanted || !x || !y || !w || !h || !least)
                return fail("assert-ink: needs #rrggbb x y w h min [max]");
            int const most = int_arg(6).value_or(1 << 30);
            Bitmap const& frame = browser.frame();
            int count = 0;
            for (int py = std::max(0, *y); py < std::min(frame.height(), *y + *h); ++py) {
                for (int px = std::max(0, *x); px < std::min(frame.width(), *x + *w); ++px) {
                    Color const c = frame.pixel(px, py);
                    if (std::abs(c.r - wanted->r) <= 64 && std::abs(c.g - wanted->g) <= 64 && std::abs(c.b - wanted->b) <= 64)
                        ++count;
                }
            }
            if (count < *least || count > most)
                fail("assert-ink: " + std::to_string(count) + " pixels of " + args[0] + " in (" + std::to_string(*x) + ", " + std::to_string(*y) + ") "
                    + std::to_string(*w) + " x " + std::to_string(*h) + ", expected " + std::to_string(*least) + " to " + std::to_string(most));
        } else if (command == "assert-focus") {
            bool const focused = browser.address_focused();
            if ((argument == "address") != focused)
                fail("assert-focus: focus is on the " + std::string(focused ? "address bar" : "page"));
        } else if (command == "assert-focused-id") {
            // The focused element by its id, any element, in any frame; "none" for none.
            std::string const id = browser.focused_element_id();
            expect_equal("assert-focused-id", id.empty() ? std::string("none") : id, argument);
        } else if (command == "focus-element") {
            // `focus-element <id>`: the focus moved there as an assistive
            // tool moves it (Browser::focus_element); `focus-element <id>
            // refused` asserts it is no focusable area and stays unfocused.
            std::size_t const gap = argument.find(' ');
            std::string const id = argument.substr(0, gap);
            bool const refused = gap != std::string::npos && argument.substr(gap + 1) == "refused";
            bool const focused = browser.focus_element_with_id(id);
            settle();
            if (focused == refused)
                fail("focus-element: \"" + id + "\" was " + (focused ? "focused" : "refused"));
        } else if (command == "assert-chrome-focus") {
            // The toolbar stop the keyboard is on, or "none" while the page has it.
            std::string const at = browser.chrome_focus_name();
            expect_equal("assert-chrome-focus", at.empty() ? std::string("none") : at, argument);
        } else if (command == "focus") {
            if (!browser.focus_control(argument))
                return fail("focus: no control named \"" + argument + "\"");
        } else if (command == "assert-value") {
            std::size_t const separator = argument.find(' ');
            std::string const name = argument.substr(0, separator);
            std::string const expected
                = separator == std::string::npos ? "" : argument.substr(separator + 1);
            std::optional<std::string> const value = browser.control_value(name);
            if (!value)
                return fail("assert-value: no control named \"" + name + "\"");
            expect_equal("assert-value " + name, *value, expected);
        } else if (command == "assert-focused") {
            expect_equal("assert-focused", browser.focused_control_name(), argument);
        } else if (command == "drag") {
            auto const x1 = int_arg(0);
            auto const y1 = int_arg(1);
            auto const x2 = int_arg(2);
            auto const y2 = int_arg(3);
            if (!x1 || !y1 || !x2 || !y2)
                return fail("drag: needs x1 y1 x2 y2");
            browser.mouse_move(*x1, *y1);
            browser.mouse_down(*x1, *y1, 1);
            browser.mouse_move(*x2, *y2);
            browser.mouse_up(*x2, *y2, 1);
            settle();
        } else if (command == "select-text") {
            if (!browser.select_text(argument))
                return fail("select-text: no text run contains \"" + argument + "\"");
        } else if (command == "assert-selection") {
            expect_equal("assert-selection", browser.selected_text(), argument);
        } else if (command == "reader") {
            browser.toggle_reader();
            settle();
        } else if (command == "inspect-text") {
            if (!browser.inspect_text(argument))
                return fail("inspect-text: no text run contains \"" + argument + "\"");
        } else if (command == "assert-inspected") {
            expect_equal("assert-inspected", browser.inspected_summary(), argument);
        } else if (command == "assert-hints") {
            expect_equal("assert-hints", std::to_string(browser.hint_count()), argument);
        } else if (command == "assert-find") {
            expect_equal("assert-find", browser.find_status(), argument);
        } else if (command == "spell-dictionary") {
            // `spell-dictionary <aff> <dic>`: spelling checked from here on with
            // this dictionary (relative to the script), read at once.
            std::istringstream words(argument);
            std::string aff;
            std::string dic;
            words >> aff >> dic;
            auto const read = [&](std::string const& name) {
                std::ifstream file(directory / name, std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            };
            std::unique_ptr<text::SpellDictionary> dictionary = text::SpellDictionary::load(read(aff), read(dic));
            if (!dictionary)
                return fail("spell-dictionary: cannot read " + aff + " and " + dic);
            auto spell = std::make_shared<SpellService>("", std::vector<std::string> {}, "");
            spell->use_dictionary(std::move(dictionary));
            browser.set_spell_service(std::move(spell));
            settle();
        } else if (command == "os-drag-data") {
            // `os-drag-data <format> <text>`: what a drag from another program
            // will offer in that format (a file: URI list's paths relative to
            // the script are made whole).
            std::istringstream words(argument);
            std::string format;
            words >> format;
            std::string text;
            std::getline(words, text);
            if (!text.empty() && text.front() == ' ')
                text.erase(0, 1);
            if (format == "text/uri-list") {
                std::istringstream paths(text);
                std::string joined;
                for (std::string path; paths >> path;) {
                    // (An address with a scheme of its own is offered as it is.)
                    if (path.find("://") != std::string::npos) {
                        joined += path + "\r\n";
                        continue;
                    }
                    // file:///home/… or file:///C:/… (RFC 8089), a space as %20.
                    std::string whole = (std::filesystem::path(path).is_absolute() ? std::filesystem::path(path) : directory / path).generic_string();
                    if (whole.empty() || whole.front() != '/')
                        whole.insert(0, "/");
                    std::string uri = "file://";
                    for (char const c : whole)
                        uri += c == ' ' ? std::string("%20") : std::string(1, c);
                    joined += uri + "\r\n";
                }
                text = joined;
            }
            os_drag_offer.emplace_back(format, text);
        } else if (command == "os-drag-enter" || command == "os-drag-move" || command == "os-drag-drop") {
            // `os-drag-enter|move|drop <x> <y>`: the drag from another program
            // comes over the window, moves, is let go.
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            if (!x || !y)
                return fail(command + ": needs x y");
            if (command == "os-drag-enter") {
                std::vector<std::string> formats;
                for (auto const& [format, text] : os_drag_offer)
                    formats.push_back(format);
                auto offer = os_drag_offer;
                browser.drag_enter(*x, *y, formats,
                    [offer](std::string const& format) -> std::optional<std::string> {
                        for (auto const& [kept, text] : offer) {
                            if (kept == format)
                                return text;
                        }
                        return std::nullopt;
                    },
                    [answer = os_drag_answer](platform::Window::DragAction action, std::string const&) {
                        *answer = action == platform::Window::DragAction::Move ? "move"
                            : action == platform::Window::DragAction::Copy   ? "copy"
                            : action == platform::Window::DragAction::Link   ? "link"
                                                                             : "none";
                    });
            } else if (command == "os-drag-move") {
                browser.drag_move(*x, *y);
            } else {
                bool const taken = browser.drag_drop(*x, *y);
                os_drag_offer.clear();
                *os_drag_answer = taken ? "taken" : "refused";
            }
            settle();
        } else if (command == "assert-drag-answer") {
            // `assert-drag-answer none|copy|move|link|taken|refused`: what the
            // window was last told of the drag from another program.
            expect_equal("assert-drag-answer", *os_drag_answer, argument);
        } else if (command == "desktop-chooser") {
            // `desktop-chooser none|yes`: whether the desktop has a chooser
            // to show; with none the window draws its own, opened in
            // `chooser-folder` (relative to the script).
            chooser->unavailable = argument == "none";
        } else if (command == "chooser-folder") {
            browser.set_builtin_chooser_folder(resolve(argument).lexically_normal().string());
        } else if (command == "assert-own-chooser") {
            // `assert-own-chooser <folder> | <rows>`: what the window's own
            // chooser shows (its folder relative to the script), or `none`.
            std::optional<std::string> shown = browser.builtin_chooser_shows();
            if (shown) {
                std::string const base = std::filesystem::path(directory).lexically_normal().string();
                std::string const folder = shown->substr(0, shown->find(" | "));
                std::string relative = std::filesystem::path(folder).lexically_relative(base).generic_string();
                *shown = relative + shown->substr(shown->find(" | "));
            }
            expect_equal("assert-own-chooser", shown ? *shown : std::string("none"), argument);
        } else if (command == "choose-files") {
            // `choose-files [<path>...]`: the open file chooser answers with
            // these files (relative to the script), or with none: cancelled.
            // A path written `downloads:<name>` is in the script's downloads
            // folder (`downloads-folder`), its own folder made first: where
            // a save chooser is answered with a place to save to.
            if (!browser.file_chooser_open())
                return fail("choose-files: no file chooser is open");
            std::vector<std::string> paths;
            std::istringstream words(argument);
            for (std::string word; words >> word;) {
                if (word.starts_with("downloads:")) {
                    std::filesystem::path const place
                        = folder_of_its_own("downloads") / word.substr(10);
                    std::error_code error;
                    std::filesystem::create_directories(place.parent_path(), error);
                    paths.push_back(place.string());
                    continue;
                }
                paths.push_back(std::filesystem::path(word).is_absolute() ? word : (directory / word).string());
            }
            chooser->paths = std::move(paths);
            for (int step = 0; step < 6 && browser.file_chooser_open(); ++step) {
                browser.tick();
                browser.run_scripts();
            }
            settle();
            for (int step = 0; step < 4; ++step) {
                browser.tick();
                browser.run_scripts();
            }
        } else if (command == "assert-chooser") {
            // `assert-chooser open|closed [<count>]`: whether a file chooser is
            // open, and how many have opened in all.
            std::istringstream words(argument);
            std::string state;
            int count = -1;
            words >> state >> count;
            expect_equal("assert-chooser", browser.file_chooser_open() ? "open" : "closed", state);
            if (count >= 0)
                expect_equal("assert-chooser count", std::to_string(chooser->opened), std::to_string(count));
        } else if (command == "assert-chooser-filters") {
            // `assert-chooser-filters <text>`: the last chooser's filters and
            // flags, as "multiple;directory;name=patterns|types,...".
            std::string text = std::string(chooser->last.multiple ? "multiple" : "single") + (chooser->last.directory ? ";directory" : "");
            for (platform::FileFilter const& filter : chooser->last.filters) {
                text += ";" + filter.name + "=";
                for (std::string const& pattern : filter.patterns)
                    text += pattern + " ";
                for (std::string const& type : filter.mime_types)
                    text += type + " ";
                if (text.back() == ' ')
                    text.pop_back();
            }
            expect_equal("assert-chooser-filters", text, argument);
        } else if (command == "notifier") {
            // `notifier`: the desktop has a notification service from here
            // on — the script's own, which shows nothing anywhere.
            browser.set_notifier(&notifier);
            browser.set_on_raise_window([this](std::string const& token) { raised.push_back(token.empty() ? "-" : token); });
            settle();
        } else if (command == "capture-devices") {
            // `capture-devices`: the machine has cameras and microphones
            // from here on, none of which is there.
            browser.set_capture_devices(platform::virtual_capture_devices(clock_ms.reader()), false);
        } else if (command == "assert-recording") {
            // `assert-recording [words]`: what the tab in front says its
            // page is recording with.
            expect_equal("assert-recording", browser.tab_recording(browser.active_tab()), argument);
        } else if (command == "assert-raised") {
            // `assert-raised <token>,<token>…` (or `none`): each time the
            // window was brought to the front for a notice, with the token
            // the desktop gave the press.
            std::string list;
            for (std::string const& token : raised)
                list += (list.empty() ? "" : ",") + token;
            expect_equal("assert-raised", list.empty() ? std::string("none") : list, argument);
        } else if (command == "assert-question") {
            // `assert-question [<site>]`: the site whose question the bar
            // under the toolbar asks; with no site, that there is no bar.
            std::string const site = browser.notification_question(); // the site alone, where that is what asks
            expect_equal("assert-question", site.empty() ? browser.question() : site, argument);
            if (browser.chrome_layout().permission_bar.is_empty() != argument.empty())
                fail("assert-question: the bar is " + std::string(argument.empty() ? "there" : "not there"));
        } else if (command == "assert-asks") {
            // `assert-asks [<question>]`: the whole question of that bar.
            expect_equal("assert-asks", browser.question(), argument);
        } else if (command == "assert-misspelled") {
            // `assert-misspelled <word> <word>…`: what the rich editor with
            // the focus has marked, in order (nothing: none).
            expect_equal("assert-misspelled", browser.editor_misspellings(), argument);
        } else if (command == "assert-drag-out") {
            // `assert-drag-out <format>+<format> <copy|move|copy+move>`, or
            // `none`: what the last drag that left the window carried, and
            // what it let be done.
            expect_equal("assert-drag-out", *drag_out, argument);
        } else if (command == "drag-out-end") {
            // `drag-out-end copy|move|none`: what the program it was let go
            // over did with it.
            browser.drag_out_ended(argument);
            settle();
        } else if (command == "assert-question-focus") {
            // `assert-question-focus allow|block|close|none`: the answer of
            // the question's bar the keyboard is on.
            expect_equal("assert-question-focus", browser.question_focus(), argument);
        } else if (command == "presence") {
            // `presence used|unused <seconds>|locked|unlocked`: what the
            // system would say of whether anyone is at the computer.
            if (argument == "used")
                platform::set_unused(0);
            else if (argument.starts_with("unused "))
                platform::set_unused(std::atof(argument.c_str() + 7) * 1000);
            else if (argument == "locked" || argument == "unlocked")
                platform::set_locked(argument == "locked");
            else
                return fail("presence: used, unused <seconds>, locked or unlocked");
            browser.extension_store()->idle().tell();
        } else if (command == "click-question") {
            // `click-question allow|block|close [at-once]`: a click on that
            // button of the question's bar, where it is drawn; once the
            // question has been up for long enough to be answered, or at once.
            bool const at_once = argument.ends_with(" at-once");
            std::string const button_name = argument.substr(0, argument.size() - (at_once ? 8 : 0));
            // (A sleep may end a little early, and the click would not count.)
            for (auto wait = browser.question_wait(); !at_once && wait.count() > 0; wait = browser.question_wait())
                std::this_thread::sleep_for(wait);
            ChromeLayout const chrome = browser.chrome_layout();
            Rect const button = button_name == "allow" ? chrome.permission_allow : button_name == "block" ? chrome.permission_block : chrome.permission_close;
            if (button.is_empty() || (button_name != "allow" && button_name != "block" && button_name != "close"))
                return fail("click-question: needs allow, block or close, and a question showing");
            click(button.x + button.width / 2, button.y + button.height / 2, 1);
        } else if (command == "assert-notification-sites") {
            // `assert-notification-sites <site>=allowed, <site>=blocked`:
            // everything the reader has said, in the sites' order.
            std::string said;
            for (auto const& [site, allowed] : browser.notification_sites())
                said += (said.empty() ? "" : ", ") + site + (allowed ? "=allowed" : "=blocked");
            expect_equal("assert-notification-sites", said, argument);
        } else if (command == "assert-notices") {
            // `assert-notices <showing> <ever>`: how many notices the
            // desktop is showing, and how many it was ever asked to.
            std::size_t showing = 0;
            for (ScriptedNotifier::Shown const& one : notifier.shown)
                showing += one.gone ? 0 : 1;
            expect_equal("assert-notices", std::to_string(showing) + " " + std::to_string(notifier.shown.size()), argument);
        } else if (command == "assert-notice") {
            // `assert-notice <n> <title> | <body> | <site>[ | picture WxH][ | stays][ | silent]`:
            // the nth notice the desktop was asked to show, from 1.
            auto const n = int_arg(0);
            std::size_t const gap = argument.find(' ');
            if (!n || *n < 1 || static_cast<std::size_t>(*n) > notifier.shown.size() || gap == std::string::npos)
                return fail("assert-notice: no notice " + argument.substr(0, gap) + " (" + std::to_string(notifier.shown.size()) + " shown)");
            platform::Notice const& notice = notifier.shown[static_cast<std::size_t>(*n - 1)].notice;
            std::string const picture = notice.picture
                ? " | picture " + std::to_string(notice.picture->width()) + "x" + std::to_string(notice.picture->height())
                : std::string();
            expect_equal("assert-notice", trim(notice.title + " | " + notice.body + " | " + notice.site + picture + (notice.stays ? " | stays" : "") + (notice.silent ? " | silent" : "")),
                trim(argument.substr(gap + 1)));
        } else if (command == "notice-press" || command == "notice-dismiss") {
            // `notice-press <n>` / `notice-dismiss <n>`: what the reader
            // does to the nth notice, on the desktop.
            auto const n = int_arg(0);
            bool const done = n && *n >= 1 && (command == "notice-press" ? notifier.press(static_cast<std::size_t>(*n)) : notifier.dismiss(static_cast<std::size_t>(*n)));
            if (!done)
                return fail(command + ": no such notice showing");
            settle();
        } else if (command == "assert-blocked") {
            expect_equal("assert-blocked", std::to_string(browser.blocked_requests()), argument);
        } else if (command == "caret-blink") {
            // `caret-blink on|off [<half ms> <rest ms>]`: carets blink as a
            // real window's do, on the run's own clock (`advance` moves it),
            // at the rate given or the desktop's.
            std::optional<platform::CaretBlink> fixed;
            if (args.size() >= 3) {
                auto const half = int_arg(1);
                auto const rest = int_arg(2);
                if (!half || !rest)
                    return fail("caret-blink: on <half ms> <rest ms>");
                fixed = platform::CaretBlink { *half, *rest };
            }
            browser.set_caret_blinks(!args.empty() && args[0] == "on", fixed);
        } else if (command == "advance") {
            // `advance <ms> [<times>]`: the clock moves and the timers due
            // run, `times` over, so a chain of timers each set by the last
            // (a fade in steps) runs through as it would in a window.
            auto const ms = int_arg(0);
            if (!ms || *ms < 0)
                return fail("advance: needs a number of milliseconds");
            auto const times = args.size() > 1 ? int_arg(1) : std::optional<int> { 1 };
            if (!times || *times < 1)
                return fail("advance: the second number is how many times to advance");
            for (int i = 0; i < *times; ++i) {
                clock_ms += *ms;
                browser.clock_moved();
                settle();
            }
        } else if (command == "wait") {
            // `wait <ms>`: that long passes by the wall clock, and the
            // script's clock with it, the shell taking its turns meanwhile:
            // time as a window has it, in which a page's timers and frames
            // come due as they would there. For what goes on in its own
            // time and says nothing when it is done (an extension's
            // background starting on a thread of its own, a popup that
            // waits a few frames before it shows itself), which a script
            // that tries real extensions waits out; a test has no use for it.
            auto const ms = int_arg(0);
            if (!ms || *ms < 0)
                return fail("wait: needs a number of milliseconds");
            pass_by_the_wall(*ms, [] {});
        } else if (command == "follow") {
            // `follow <ms> <commands>`: that long passes as with `wait`, and
            // what another program adds to the commands file meanwhile is
            // run as accessibility-serve would. For a program that drives
            // the browser by what its pages tell it.
            auto const ms = int_arg(0);
            if (!ms || *ms < 0 || args.size() != 2)
                return fail("follow <ms> <commands>");
            FollowedFile added;
            pass_by_the_wall(*ms, [&, from = resolve(args[1])] { run_added(from, added); });
        } else if (command == "act") {
            // The reader has just acted on the window, as a press that
            // lands on nothing would have it.
            browser.note_reader_act();
        } else if (command == "access-answer") {
            // `access-answer allow|deny|ask`: what an extension that asks
            // for permissions is told from here on, at once and whether or
            // not the reader has acted; `ask` puts it to the reader again.
            if (argument != "allow" && argument != "deny" && argument != "ask")
                return fail("access-answer: needs allow, deny or ask");
            browser.plan_access_answers(argument == "ask" ? std::nullopt : std::optional<bool> { argument == "allow" });
        } else if (command == "assert-console") {
            if (browser.console_text().find(argument) == std::string::npos)
                fail("assert-console: \"" + argument + "\" not found in:\n" + browser.console_text());
        } else if (command == "echo") {
            out << argument << "\n";
        } else if (command == "page-script") {
            // `page-script <source>`: the rest of the line run in the page,
            // then its loads and timers settled.
            if (!browser.run_page_script(argument))
                return fail("page-script: the page has no realm");
            settle();
        } else if (command == "accessibility-serve") {
            std::optional<int> const ms = int_arg(0);
            if (!ms || *ms < 0) {
                fail("accessibility-serve <ms> [<file> [<commands>]]");
                return;
            }
            std::optional<std::filesystem::path> until;
            if (args.size() > 1)
                until = resolve(args[1]);
            std::optional<std::filesystem::path> commands;
            if (args.size() > 2)
                commands = resolve(args[2]);
            serve_accessibility(*ms, until, commands);
        } else if (command == "assert-a11y-trees") {
            // How many accessibility trees this process ever made: none
            // until an assistive tool shows itself.
            std::optional<int> const expected = int_arg(0);
            if (!expected)
                return fail("assert-a11y-trees <n>");
            expect_equal("assert-a11y-trees", std::to_string(a11y::Tree::instances()), std::to_string(*expected));
        } else if (command == "print-pixel") {
            // `print-pixel <x> <y>`: what the frame holds there, said and
            // never judged — for whoever is writing a test, to read a
            // pixel before asserting it.
            auto const x = int_arg(0);
            auto const y = int_arg(1);
            if (!x || !y)
                return fail("print-pixel: needs x y");
            Color const actual = browser.frame().pixel(*x, *y);
            char text[16];
            std::snprintf(text, sizeof text, "#%02x%02x%02x%02x", actual.r, actual.g, actual.b, actual.a);
            out << "pixel (" << *x << ", " << *y << ") is " << text << "\n";
        } else if (command == "find-pixel") {
            // `find-pixel <#rrggbb> [<x> <y> <w> <h>]`: where the frame is
            // exactly that color — in the box given, else anywhere — the
            // first few places and how many in all. Said, never judged: it
            // finds the one pixel of a glyph its color fully covers, or
            // shows that a color is nowhere, before an assertion is written.
            std::optional<Color> const wanted = !args.empty() ? parse_theme_color(args[0]) : std::nullopt;
            if (!wanted)
                return fail("find-pixel: needs #rrggbb, then perhaps x y w h");
            Bitmap const& frame = browser.frame();
            int const from_x = std::max(0, int_arg(1).value_or(0));
            int const from_y = std::max(0, int_arg(2).value_or(0));
            int const to_x = std::min(frame.width(), from_x + int_arg(3).value_or(frame.width()));
            int const to_y = std::min(frame.height(), from_y + int_arg(4).value_or(frame.height()));
            int found = 0;
            std::string places;
            for (int y = from_y; y < to_y; ++y) {
                for (int x = from_x; x < to_x; ++x) {
                    if (!(frame.pixel(x, y) == *wanted))
                        continue;
                    if (found < 8)
                        places += " (" + std::to_string(x) + ", " + std::to_string(y) + ")";
                    ++found;
                }
            }
            out << "find-pixel " << args[0] << ": " << found << " in all" << (found ? ";" : "") << places
                << (found > 8 ? " ..." : "") << "\n";
        } else if (command == "dialog-answer") {
            // `dialog-answer ok [<text>]`, `cancel` or `silence` (cancel, and
            // ask no more): what the reader will say to the next question a
            // page puts to them, which is then not shown.
            PageDialogAnswer answer;
            if (args.empty() || (args[0] != "ok" && args[0] != "cancel" && args[0] != "silence"))
                return fail("dialog-answer: needs ok, cancel or silence");
            answer.accepted = args[0] == "ok";
            answer.silence = args[0] == "silence";
            if (answer.accepted && argument.size() > 3)
                answer.text = argument.substr(3);
            browser.dialogs().plan(std::move(answer));
        } else if (command == "sign-in-answer") {
            // `sign-in-answer <user name> <password>`, or `cancel`: what the
            // reader will say the next time a server wants signing in to.
            PageDialogAnswer answer;
            if (args.size() != 2 && !(args.size() == 1 && args[0] == "cancel"))
                return fail("sign-in-answer: needs a user name and a password, or cancel");
            answer.accepted = args.size() == 2;
            if (answer.accepted) {
                answer.text = args[0];
                answer.password = args[1];
            }
            browser.dialogs().plan(std::move(answer));
        } else if (command == "assert-asked") {
            // `assert-asked <kind> <site> | <message>` (PageDialogs::
            // described; nothing: no page asked) since this was last looked at.
            expect_equal("assert-asked", browser.dialogs().take_asked(), argument);
        } else if (command == "assert-field-message") {
            // `assert-field-message <text>`: what is told beside the field a
            // form refused (nothing: no message is shown).
            expect_equal("assert-field-message", browser.field_message(), argument);
        } else if (command == "assert-told" || command == "assert-not-told" || command == "press-told") {
            // `assert-told <role>: <name>[ = <value>][ (<states>)]`: what a
            // reader of the screen finds in the window outside the page,
            // whole lines as printed when it is not there;
            // `assert-not-told <text>`: no line has it in it;
            // `press-told <role>: <name>` does what such a tool would.
            ChromeAccessibility chrome;
            platform::WindowState const window = chrome.build(browser, true);
            std::vector<std::string> lines;
            std::optional<a11y::NodeId> found;
            for (auto const& [id, node] : window.chrome->nodes) {
                std::string told = std::string(a11y::role_name(node->role)) + ": " + node->name;
                if (command == "press-told" && told == argument)
                    found = id;
                if (!node->value_text.empty())
                    told += " = " + node->value_text;
                std::string states;
                for (a11y::State const state : { a11y::State::Focused, a11y::State::Selected, a11y::State::Disabled }) {
                    if ((node->states & a11y::state_bit(state)) != 0)
                        states += (states.empty() ? "" : ", ") + std::string(a11y::state_name(state));
                }
                if (!states.empty())
                    told += " (" + states + ")";
                lines.push_back(std::move(told));
            }
            if (command == "press-told") {
                if (!found)
                    return fail("press-told: nothing is told as \"" + argument + "\"");
                platform::WindowAction action;
                action.node = *found;
                action.action = "press";
                chrome.perform(browser, action);
                settle();
                return;
            }
            bool const wanted = command == "assert-told";
            bool const there = std::ranges::any_of(lines, [&](std::string const& one) { return wanted ? one == argument : one.find(argument) != std::string::npos; });
            if (there != wanted) {
                std::string all;
                for (std::string const& one : lines)
                    all += "\n    " + one;
                return fail(command + ": \"" + argument + (wanted ? "\" is not told; what is:" : "\" is told:") + all);
            }
        } else if (command == "assert-dialog") {
            // `assert-dialog <title> | <message> | <its controls, the one
            // with the focus in brackets> [| <the field>]` (nothing: no
            // sheet): the page's thread puts it up, so it is waited for.
            auto const shown = [&] {
                DialogSheet const* const sheet = browser.dialog_sheet();
                if (!sheet)
                    return std::string();
                std::string said = to_utf8(sheet->title()) + " | " + to_utf8(sheet->message()) + " |";
                bool field = false;
                for (auto const& [name, box] : sheet->controls()) {
                    said += name == sheet->focus_name() ? " [" + name + "]" : " " + name;
                    field = field || name == "field";
                }
                for (std::size_t at = 0; (at = said.find('\n', at)) != std::string::npos; at += 2)
                    said.replace(at, 1, "\\n");
                if (field && !sheet->field_text().empty())
                    said += " | " + sheet->field_text();
                if (sheet->password_length() > 0)
                    said += " | " + std::string(sheet->password_length(), '*');
                return said;
            };
            for (int waited = 0; waited < 2500 && shown() != argument; ++waited) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                browser.tick();
                browser.run_scripts();
            }
            expect_equal("assert-dialog", shown(), argument);
        } else if (command == "click-dialog") {
            // `click-dialog ok|cancel|silence|field`: a click where it is drawn.
            DialogSheet const* const sheet = browser.dialog_sheet();
            std::optional<Rect> box;
            if (sheet) {
                for (auto const& [name, where] : sheet->controls()) {
                    if (name == argument)
                        box = where;
                }
            }
            if (!box)
                return fail("click-dialog: no " + argument + " on a page's sheet");
            click(box->x + box->width / 2, box->y + box->height / 2, 1);
        } else if (command == "assert-window-closes") {
            // The window was asked to close, and every page let it.
            settle();
            if (browser.take_window_request() != Browser::WindowRequest::Close)
                fail("assert-window-closes: the window stays open");
        } else if (command == "assert-key-sheet") {
            // `assert-key-sheet <what it shows>` (KeySheet::shows; nothing:
            // no sheet). Its ceremony runs on threads of its own, so the
            // sheet is waited for, a few seconds at most, as the reader
            // waits for the key; then the pages take up what came.
            for (int waited = 0; waited < 2500 && browser.key_sheet_shows() != argument; ++waited) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                browser.tick();
                browser.run_scripts();
            }
            settle();
            expect_equal("assert-key-sheet", browser.key_sheet_shows(), argument);
        } else if (command == "assert-key-focus") {
            expect_equal("assert-key-focus", browser.key_sheet_focus(), argument);
        } else if (command == "click-key-sheet") {
            // `click-key-sheet cancel|continue|close|block|allow|field-<n>`
            // or `click-key-sheet account <n>`: a click where it is drawn.
            std::optional<Rect> box;
            if (!args.empty() && args[0] == "account" && args.size() == 2) {
                if (auto const n = int_arg(1); n && *n >= 0)
                    box = browser.key_sheet_account(static_cast<std::size_t>(*n));
            } else {
                box = browser.key_sheet_button(argument);
            }
            if (!box)
                return fail("click-key-sheet: no " + argument + " on the sheet");
            click(box->x + box->width / 2, box->y + box->height / 2, 1);
        } else if (command == "wait-key-requests") {
            // `wait-key-requests <n>`: until that many security key requests
            // have not been told to their pages (a few seconds at most).
            auto const n = int_arg(0);
            if (!n || *n < 0)
                return fail("wait-key-requests: needs a count");
            for (int waited = 0; waited < 2500 && browser.security_key_requests() != static_cast<std::size_t>(*n); ++waited) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                browser.tick();
                browser.run_scripts();
            }
            settle();
            expect_equal("wait-key-requests", std::to_string(browser.security_key_requests()), argument);
        } else if (command == "assert-tab-key-request") {
            // `assert-tab-key-request <tab> yes|no`.
            auto const n = int_arg(0);
            if (!n || *n < 0 || args.size() != 2)
                return fail("assert-tab-key-request: needs a tab and yes or no");
            expect_equal("assert-tab-key-request", browser.tab_has_key_request(static_cast<std::size_t>(*n)) ? "yes" : "no", args[1]);
        } else if (std::optional<std::string> const extra = extension ? extension(command, argument) : std::nullopt) {
            if (!extra->empty())
                return fail(command + ": " + *extra);
            settle();
        } else {
            fail("unknown command: " + command);
        }
    }
};

} // namespace

ScriptResult run_script(Browser& browser, std::string const& path, bool update_goldens,
    std::ostream& out, ScriptExtension extension)
{
    std::ifstream file(path);
    Runner runner { browser, std::filesystem::absolute(std::filesystem::path(path)).parent_path(),
        update_goldens, out, {}, 0, 0, {}, {}, std::filesystem::path(path).stem().string() };
    runner.extension = std::move(extension);
    if (!file) {
        runner.fail("cannot read script " + path);
        return runner.result;
    }
    browser.set_clock(runner.clock_ms.reader());
    // A drag that leaves the window goes to the script's desktop, which keeps
    // what it was offered; the script says how it ends (drag-out-end).
    browser.set_drag_out([offered = runner.drag_out](platform::Window::DragOut const& drag) {
        std::string formats;
        for (auto const& [format, value] : drag.data)
            formats += (formats.empty() ? "" : "+") + format;
        *offered = formats + " " + (drag.copy && drag.move ? "copy+move" : drag.move ? "move" : drag.copy ? "copy" : "nothing");
        return true;
    });
    browser.set_file_chooser([answer = runner.chooser](platform::FileChoice choice) -> std::unique_ptr<platform::FileChooser> {
        ++answer->opened;
        answer->last = std::move(choice);
        answer->paths.reset();
        return std::make_unique<ScriptedChooser>(answer);
    });
    // The pages' Date moves with that clock, as in a browser.
    js::DateFollows const date_follows(runner.clock_ms.reader());
    // The new-tab page's time: a Monday morning, the same on every machine.
    browser.set_wall_clock([] { return WallTime { 2026, 1, 5, 1, 9, 41, 20 }; });
    browser.set_preconnects(false); // a script opens no connection the reader did not ask for
    // And hands no file to the desktop: what was asked is kept, for assert-opened.
    // Downloads go through the script's hands; a lost one is tried again at
    // once, and the list is drawn again for every piece that arrives.
    browser.set_download_fetch([real = browser.download_fetch(), held = runner.downloads](DownloadManager::Request const& request,
                                   std::shared_ptr<net::BodySink> const& sink) { return held->fetch(real, request, sink); });
    browser.set_download_retries(3, 1);
    Browser::set_downloads_refresh_ms(0);
    browser.set_file_opener([opened = runner.opened, refuses = runner.desktop_refuses](std::string const& asked_path, platform::OpenAs how,
                                std::function<void(bool taken)> const& done) {
        *opened = std::string(how == platform::OpenAs::File ? "open " : "show ") + asked_path;
        if (done)
            done(!*refuses);
    });
    // The time in the world begins at that same Monday morning and moves
    // with the script's clock; a moment's calendar day and time of day are
    // worked out as at Greenwich, so that they are the same on every machine.
    browser.set_time_source(
        [now_ms = runner.clock_ms.reader()] { return std::int64_t { 1767606080 } + static_cast<std::int64_t>(now_ms() / 1000.0); },
        [](std::int64_t moment) {
            std::int64_t const days = (moment >= 0 ? moment : moment - 86399) / 86400;
            std::int64_t const of_day = moment - days * 86400;
            // The civil date of a day count (from 1970-01-01), by eras of 400 years.
            std::int64_t const z = days + 719468;
            std::int64_t const era = (z >= 0 ? z : z - 146096) / 146097;
            std::int64_t const day_of_era = z - era * 146097;
            std::int64_t const year_of_era = (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
            std::int64_t const day_of_year = day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);
            std::int64_t const month_from_march = (5 * day_of_year + 2) / 153;
            std::int64_t const day = day_of_year - (153 * month_from_march + 2) / 5 + 1;
            std::int64_t const month = month_from_march < 10 ? month_from_march + 3 : month_from_march - 9;
            std::int64_t const year = year_of_era + era * 400 + (month <= 2 ? 1 : 0);
            std::int64_t const weekday = ((days % 7) + 11) % 7; // 1970-01-01 was a Thursday
            return WallTime { static_cast<int>(year), static_cast<int>(month), static_cast<int>(day), static_cast<int>(weekday),
                static_cast<int>(of_day / 3600), static_cast<int>(of_day / 60 % 60), static_cast<int>(of_day % 60) };
        });
    std::string line;
    while (!runner.skipping && std::getline(file, line)) {
        ++runner.line_number;
        runner.run_line(line);
    }
    if (runner.result.failures == 0) {
        for (auto const& [purpose, folder] : runner.own_folders) {
            std::error_code error;
            std::filesystem::remove_all(folder, error);
        }
    }
    if (runner.result.failures == 0)
        out << "PASS " << std::filesystem::path(path).filename().string() << " (" << runner.result.commands
            << " commands)\n";
    else
        out << "FAILED " << std::filesystem::path(path).filename().string() << ": "
            << runner.result.failures << " failure(s) in " << runner.result.commands << " commands\n";
    runner.accessibility.reset(); // the bridge, out of the pages' reach first
    browser.set_notifier(nullptr); // the script's notifier ends with it
    browser.set_on_raise_window(nullptr);
    browser.set_file_chooser(nullptr);
    browser.set_drag_out(nullptr);
    browser.set_spell_service(nullptr);
    return runner.result;
}

}
