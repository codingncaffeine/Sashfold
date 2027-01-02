// A page's process (platform/linux/PageProcess.h): what is said over its pipe
// comes as it was sent, neither side waits for one that does not read, and
// from inside there is nothing of the reader's to be had.
#include "Test.h"

#include "platform/Fonts.h"
#include "platform/SharedMemory.h"
#include "platform/linux/PageProcess.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

using namespace sashfold;
using namespace sashfold::platform;

namespace {

using Clock = std::chrono::steady_clock;

std::vector<std::uint8_t> bytes_of(std::string const& text) { return { text.begin(), text.end() }; }
std::string text_of(MessagePipe::Message const& message) { return { message.bytes.begin(), message.bytes.end() }; }

std::string outcome(bool done) { return done ? "yes" : std::string("no ") + std::strerror(errno); }

bool opens(std::string const& path, int how = O_RDONLY)
{
    Descriptor const file(::open(path.c_str(), how | O_CLOEXEC, 0600));
    return file.get() >= 0;
}

// What the page's process does when it is asked to.
std::string tried(std::string const& what, std::string const& with)
{
    if (what == "read")
        return outcome(opens(with));
    if (what == "write")
        return outcome(opens(with, O_WRONLY));
    if (what == "make")
        return outcome(opens(with, O_WRONLY | O_CREAT | O_EXCL));
    if (what == "list") {
        DIR* const folder = ::opendir(with.c_str());
        std::string const said = outcome(folder != nullptr);
        if (folder)
            ::closedir(folder);
        return said;
    }
    if (what == "socket")
        return outcome(Descriptor(::socket(with == "local" ? AF_UNIX : AF_INET, SOCK_STREAM, 0)).get() >= 0);
    if (what == "pair") {
        int both[2];
        return outcome(::socketpair(AF_UNIX, SOCK_DGRAM, 0, both) == 0);
    }
    if (what == "signal")
        return outcome(::kill(static_cast<pid_t>(std::stol(with)), 0) == 0);
    if (what == "program") {
        char* const words[] = { const_cast<char*>("/bin/true"), nullptr };
        ::execv(words[0], words);
        return outcome(false);
    }
    if (what == "thread") {
        bool ran = false;
        std::thread([&ran] { ran = true; }).join();
        return outcome(ran);
    }
    if (what == "code") {
        void* const at = ::mmap(nullptr, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return outcome(at != MAP_FAILED);
    }
    return "no such thing to try";
}

void page(MessagePipe& pipe)
{
    while (std::optional<MessagePipe::Message> heard = pipe.receive()) {
        std::string const said = text_of(*heard);
        std::size_t const gap = said.find(' ');
        std::string const word = said.substr(0, gap);
        std::string const rest = gap == std::string::npos ? std::string() : said.substr(gap + 1);
        if (word == "echo") {
            std::vector<int> files;
            for (Descriptor const& file : heard->files)
                files.push_back(file.get());
            pipe.send(heard->bytes, files);
        } else if (word == "crash") {
            ::signal(SIGABRT, SIG_DFL);
            std::abort();
        } else if (word == "sleep") {
            std::this_thread::sleep_for(std::chrono::seconds(60));
        } else if (word == "leave") {
            return;
        } else if (word == "fill") {
            // A file of the window's, written through what was sent of it.
            std::shared_ptr<SharedBlock> const block
                = heard->files.size() == 1 ? SharedBlock::take(::dup(heard->files.front().get()), 4096) : nullptr;
            pipe.send(bytes_of(block ? std::string(reinterpret_cast<char const*>(block->bytes().data()), 5) : "none"));
        } else {
            pipe.send(bytes_of(tried(word, rest)));
        }
    }
}

std::string answer(PageProcess& process, std::string const& asked)
{
    if (!process.pipe().send(bytes_of(asked)))
        return "not sent";
    std::optional<MessagePipe::Message> const heard = process.pipe().receive();
    return heard ? text_of(*heard) : "gone";
}

double ms_since(Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); }

void test_messages()
{
    std::unique_ptr<PageProcess> const process = start_page_process();
    CHECK(process != nullptr);
    if (!process)
        return;
    CHECK(process->number() > 0);
    CHECK_EQ(answer(*process, "echo one"), std::string("echo one"));
    // Many, in order, some of them longer than a socket holds.
    std::vector<std::string> sent;
    for (int i = 0; i < 300; ++i)
        sent.push_back("echo " + std::to_string(i) + std::string(i % 50 == 0 ? 3'000'000 : static_cast<std::size_t>(i), 'x'));
    std::thread saying([&] {
        for (std::string const& one : sent)
            process->pipe().send(bytes_of(one));
    });
    bool all = true;
    for (std::string const& one : sent) {
        std::optional<MessagePipe::Message> const heard = process->pipe().receive();
        all = all && heard && text_of(*heard) == one;
    }
    saying.join();
    CHECK(all);

    // A file goes there and comes back as another number for the same file.
    std::shared_ptr<SharedBlock> const block = SharedBlock::make(4096);
    CHECK(block != nullptr);
    if (block) {
        std::memcpy(block->bytes().data(), "hello", 5);
        int const file = block->descriptor();
        process->pipe().send(bytes_of("fill"), { &file, 1 });
        std::optional<MessagePipe::Message> const said = process->pipe().receive();
        CHECK_EQ(said ? text_of(*said) : std::string(), std::string("hello"));
        process->pipe().send(bytes_of("echo file"), { &file, 1 });
        std::optional<MessagePipe::Message> const back = process->pipe().receive();
        CHECK(back && back->files.size() == 1);
    }
}

void test_kept_in(std::string const& folder)
{
    std::unique_ptr<PageProcess> const process = start_page_process();
    CHECK(process != nullptr);
    if (!process)
        return;
    std::string const denied = std::string("no ") + std::strerror(EACCES);
    std::string const refused = std::string("no ") + std::strerror(EPERM);
    std::string const mine = folder + "/letter.txt";
    CHECK(opens(mine));
    CHECK_EQ(answer(*process, "read " + mine), denied);
    CHECK_EQ(answer(*process, "write " + mine), denied);
    CHECK_EQ(answer(*process, "make " + folder + "/made.txt"), denied);
    CHECK_EQ(answer(*process, "list " + folder), denied);
    CHECK_EQ(answer(*process, "read /etc/passwd"), denied);
    CHECK_EQ(answer(*process, "read /proc/" + std::to_string(::getpid()) + "/environ"), denied);
    CHECK_EQ(answer(*process, "make /tmp/sashfold-page-made"), denied);
    CHECK_EQ(answer(*process, "make /dev/shm/sashfold-page-made"), denied);
    CHECK_EQ(answer(*process, "socket network"), denied);
    CHECK_EQ(answer(*process, "socket local"), denied);
    CHECK_EQ(answer(*process, "pair"), denied);
    CHECK_EQ(answer(*process, "signal " + std::to_string(::getpid())), denied);
    CHECK_EQ(answer(*process, "signal -1"), denied);
    // And what it needs it has.
    CHECK_EQ(answer(*process, "signal " + std::to_string(process->number())), std::string("yes"));
    CHECK_EQ(answer(*process, "read " + folder + "/fonts/one.ttf"), std::string("yes"));
    CHECK_EQ(answer(*process, "write " + folder + "/fonts/one.ttf"), denied);
    CHECK_EQ(answer(*process, "list /usr/lib"), std::string("yes"));
    CHECK_EQ(answer(*process, "read /proc/self/maps"), std::string("yes"));
    CHECK_EQ(answer(*process, "thread"), std::string("yes"));
    CHECK_EQ(answer(*process, "code"), std::string("yes"));
    // (A sanitizer's process may start its symbolizer. Not every clang has the
    // macros that say there is one.)
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    bool const may_start = true;
#elif defined(__has_feature)
    bool const may_start = __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer);
#else
    bool const may_start = false;
#endif
    if (!may_start)
        CHECK_EQ(answer(*process, "program"), refused);
}

void test_ends()
{
    // One that crashes is gone, and the next is as good as new.
    std::unique_ptr<PageProcess> crashes = start_page_process();
    std::unique_ptr<PageProcess> const beside = start_page_process();
    CHECK(crashes && beside);
    if (!crashes || !beside)
        return;
    CHECK_EQ(answer(*crashes, "crash"), std::string("gone"));
    CHECK(!crashes->pipe().send(bytes_of("echo after")));
    CHECK_EQ(answer(*beside, "echo beside"), std::string("echo beside"));

    // One that does not read holds nobody up, and ends when it is let go.
    std::unique_ptr<PageProcess> sleeps = start_page_process();
    CHECK(sleeps != nullptr);
    if (sleeps) {
        pid_t const number = sleeps->number();
        sleeps->pipe().send(bytes_of("sleep"));
        std::vector<std::uint8_t> const much(20'000'000, 7);
        Clock::time_point const began = Clock::now();
        for (int i = 0; i < 5; ++i)
            CHECK(sleeps->pipe().send(much));
        sleeps.reset();
        CHECK(ms_since(began) < 5000);
        bool gone = false;
        for (Clock::time_point const from = Clock::now(); !gone && ms_since(from) < 10000;) {
            gone = ::kill(number, 0) != 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(gone);
    }

    // One that is done goes by itself, and a wait for it ends from here too.
    std::unique_ptr<PageProcess> const leaves = start_page_process();
    CHECK(leaves && answer(*leaves, "leave") == "gone");
    std::thread ending([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        beside->pipe().end();
    });
    CHECK(!beside->pipe().receive());
    ending.join();
}

void test_lies()
{
    // What is no message ends the pipe: more files promised than sent, a
    // length past all bounds, and one that stops in the middle.
    for (int which = 0; which < 3; ++which) {
        std::optional<std::pair<Descriptor, Descriptor>> ends = MessagePipe::ends();
        CHECK(ends.has_value());
        if (!ends)
            return;
        MessagePipe pipe(std::move(ends->first));
        std::uint32_t const header[2] = { which == 1 ? 0xffffffffu : 10u, which == 0 ? 3u : 0u };
        CHECK(::write(ends->second.get(), header, sizeof header) == static_cast<ssize_t>(sizeof header));
        if (which == 2)
            ends->second = Descriptor();
        CHECK(!pipe.receive());
        CHECK(!pipe.send(bytes_of("more")));
    }
}

}

int main()
{
    char name[] = "/tmp/sashfold-page-process-XXXXXX";
    std::string const folder = ::mkdtemp(name);
    std::filesystem::create_directories(folder + "/fonts");
    std::ofstream(folder + "/letter.txt") << "dear reader";
    std::ofstream(folder + "/fonts/one.ttf") << "a font";
    std::string why_not;
    if (!page_processes_possible(&why_not)) {
        std::cout << "SKIP page_process: " << why_not << "\n";
        std::filesystem::remove_all(folder);
        return 0;
    }
    CHECK(split_off_page_starter(page, { folder + "/fonts" }));
    Clock::time_point const began = Clock::now();
    {
        std::unique_ptr<PageProcess> const first = start_page_process();
        CHECK(first && answer(*first, "echo up") == "echo up");
    }
    std::cout << "a process up and answering in " << ms_since(began) << " ms\n";
    test_messages();
    test_kept_in(folder);
    test_ends();
    test_lies();
    std::filesystem::remove_all(folder);
    return test::report("page_process");
}
