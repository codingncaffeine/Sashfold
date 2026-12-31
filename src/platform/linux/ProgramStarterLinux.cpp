#include "platform/Process.h"

// The one way a program is started once the browser has given up starting
// any (platform/Confine.h): a process split off before that, which holds no
// page and reads nothing from the network. It is sent a name and never a
// path. What the name stands for it looks up itself, so a page that took the
// browser over could ask it for what is registered on this machine and for
// nothing else.
//
// The two speak over a socket pair, one message at a time: a program asked
// for is answered with its number and the browser's ends of its pipes, and
// one to be ended is named by that number. The socket closing is the browser
// going, and what was started goes with it.

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace sashfold::platform {

namespace {

constexpr std::size_t longest_request = 4096;
constexpr char start_word = 'S';
constexpr char end_word = 'E';

using Clock = std::chrono::steady_clock;

void close_all(std::initializer_list<int> files)
{
    for (int const file : files) {
        if (file >= 0)
            ::close(file);
    }
}

// The program with pipes for its input and output; `ours` are the ends kept.
pid_t started(ProgramToStart const& wanted, int (&ours)[2])
{
    int input[2];
    int output[2];
    if (::pipe2(input, O_CLOEXEC) != 0)
        return -1;
    if (::pipe2(output, O_CLOEXEC) != 0) {
        close_all({ input[0], input[1] });
        return -1;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    // A pipe nobody reads ends it as it would from a shell: the browser's own
    // deafness to that signal is not its to inherit.
    posix_spawnattr_t attributes;
    posix_spawnattr_init(&attributes);
    sigset_t usual;
    sigemptyset(&usual);
    sigaddset(&usual, SIGPIPE);
    posix_spawnattr_setsigdefault(&attributes, &usual);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGDEF);
    std::vector<std::string> words { wanted.program };
    words.insert(words.end(), wanted.arguments.begin(), wanted.arguments.end());
    std::vector<char*> argv;
    for (std::string& word : words)
        argv.push_back(word.data());
    argv.push_back(nullptr);
    pid_t pid = -1;
    bool const ok = ::posix_spawn(&pid, wanted.program.c_str(), &actions, &attributes, argv.data(), environ) == 0;
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    close_all({ input[0], output[1] });
    if (!ok) {
        close_all({ input[1], output[0] });
        return -1;
    }
    ours[0] = input[1];
    ours[1] = output[0];
    return pid;
}

void answer(int socket, pid_t pid, int const* files)
{
    iovec part { &pid, sizeof pid };
    msghdr message {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(2 * sizeof(int))] {};
    if (files != nullptr) {
        message.msg_control = control;
        message.msg_controllen = sizeof control;
        cmsghdr* const header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(2 * sizeof(int));
        std::memcpy(CMSG_DATA(header), files, 2 * sizeof(int));
    }
    while (::sendmsg(socket, &message, MSG_NOSIGNAL) < 0 && errno == EINTR) { }
}

[[noreturn]] void serve(int socket, ProgramResolver resolve)
{
    // What was started and still runs. One told to end has a time by which it
    // is made to.
    std::map<pid_t, std::optional<Clock::time_point>> running;
    for (;;) {
        for (auto one = running.begin(); one != running.end();) {
            int status = 0;
            if (::waitpid(one->first, &status, WNOHANG) != 0) {
                one = running.erase(one);
                continue;
            }
            if (one->second && Clock::now() >= *one->second)
                ::kill(one->first, SIGKILL);
            ++one;
        }
        pollfd waited { socket, POLLIN, 0 };
        bool ending = false;
        for (auto const& [pid, by] : running)
            ending = ending || by.has_value();
        if (int const ready = ::poll(&waited, 1, ending ? 50 : running.empty() ? -1 : 2000); ready <= 0)
            continue;
        char request[longest_request];
        ssize_t const length = ::recv(socket, request, sizeof request, 0);
        if (length < 0 && errno == EINTR)
            continue;
        if (length <= 0)
            break;
        std::string const asked(request + 1, static_cast<std::size_t>(length) - 1);
        if (request[0] == end_word && asked.size() == sizeof(pid_t)) {
            pid_t pid = 0;
            std::memcpy(&pid, asked.data(), sizeof pid);
            // (Only what was started here, and not yet waited for: the number is still its own.)
            if (auto const found = running.find(pid); found != running.end() && !found->second) {
                ::kill(pid, SIGTERM);
                found->second = Clock::now() + std::chrono::milliseconds(500);
            }
        } else if (request[0] == start_word) {
            std::optional<ProgramToStart> const wanted = resolve(asked);
            int files[2] { -1, -1 };
            pid_t const pid = wanted ? started(*wanted, files) : -1;
            if (pid > 0)
                running.emplace(pid, std::nullopt);
            answer(socket, pid, pid > 0 ? files : nullptr);
            close_all({ files[0], files[1] });
        }
    }
    for (auto const& [pid, by] : running)
        ::kill(pid, SIGTERM);
    ::_exit(0);
}

int g_starter = -1;
std::mutex g_asking;

void tell_to_end(pid_t pid)
{
    char request[1 + sizeof pid] { end_word };
    std::memcpy(request + 1, &pid, sizeof pid);
    std::lock_guard const lock(g_asking);
    while (::send(g_starter, request, sizeof request, MSG_NOSIGNAL) < 0 && errno == EINTR) { }
}

class StartedChild final : public ChildProcess {
public:
    StartedChild(pid_t pid, int to_child, int from_child)
        : m_pid(pid)
        , m_to(to_child)
        , m_from(from_child)
    {
    }
    ~StartedChild() override
    {
        end();
        close_input();
        ::close(m_from);
    }

    bool write(std::span<std::uint8_t const> bytes) override
    {
        int const to = m_to.load();
        for (std::size_t sent = 0; sent < bytes.size();) {
            ssize_t const wrote = to < 0 ? -1 : ::write(to, bytes.data() + sent, bytes.size() - sent);
            if (wrote < 0 && to >= 0 && errno == EINTR)
                continue;
            if (wrote <= 0)
                return false;
            sent += static_cast<std::size_t>(wrote);
        }
        return to >= 0;
    }

    bool read(std::span<std::uint8_t> into) override
    {
        for (std::size_t had = 0; had < into.size();) {
            ssize_t const got = ::read(m_from, into.data() + had, into.size() - had);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0)
                return false;
            had += static_cast<std::size_t>(got);
        }
        return true;
    }

    void close_input() override
    {
        if (int const to = m_to.exchange(-1); to >= 0)
            ::close(to);
    }

    void end() override
    {
        if (!m_ended.exchange(true))
            tell_to_end(m_pid);
    }

private:
    pid_t m_pid;
    std::atomic<int> m_to;
    int m_from;
    std::atomic<bool> m_ended { false };
};

}

bool split_off_program_starter(ProgramResolver resolve)
{
    int ends[2];
    if (g_starter >= 0 || ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends) != 0)
        return false;
    pid_t const pid = ::fork();
    if (pid < 0) {
        close_all({ ends[0], ends[1] });
        return false;
    }
    if (pid == 0) {
        ::close(ends[0]);
        // Nothing of the browser's own input and output is held on to.
        if (int const nowhere = ::open("/dev/null", O_RDWR | O_CLOEXEC); nowhere >= 0) {
            for (int const file : { STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO })
                ::dup2(nowhere, file);
        }
        serve(ends[1], resolve);
    }
    ::close(ends[1]);
    g_starter = ends[0];
    return true;
}

std::unique_ptr<ChildProcess> ChildProcess::start_named(std::string const& asked, ProgramResolver resolve)
{
    if (g_starter < 0) {
        std::optional<ProgramToStart> const wanted = resolve(asked);
        return wanted ? start(wanted->program, wanted->arguments) : nullptr;
    }
    if (asked.size() + 1 > longest_request)
        return nullptr;
    std::string const request = start_word + asked;
    pid_t pid = -1;
    int files[2] { -1, -1 };
    iovec part { &pid, sizeof pid };
    msghdr message {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(2 * sizeof(int))] {};
    message.msg_control = control;
    message.msg_controllen = sizeof control;
    {
        std::lock_guard const lock(g_asking);
        ssize_t done = -1;
        while ((done = ::send(g_starter, request.data(), request.size(), MSG_NOSIGNAL)) < 0 && errno == EINTR) { }
        if (done < 0)
            return nullptr;
        while ((done = ::recvmsg(g_starter, &message, MSG_CMSG_CLOEXEC)) < 0 && errno == EINTR) { }
        if (done != static_cast<ssize_t>(sizeof pid))
            return nullptr;
    }
    cmsghdr const* const header = CMSG_FIRSTHDR(&message);
    if (pid <= 0 || header == nullptr || header->cmsg_type != SCM_RIGHTS || header->cmsg_len != CMSG_LEN(2 * sizeof(int)))
        return nullptr;
    std::memcpy(files, CMSG_DATA(header), sizeof files);
    return std::make_unique<StartedChild>(pid, files[0], files[1]);
}

}
