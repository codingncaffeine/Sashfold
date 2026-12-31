#include "platform/Process.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace sashfold::platform {

namespace {

// A pipe neither of whose ends a program started later inherits.
bool private_pipe(int ends[2])
{
    if (::pipe(ends) != 0)
        return false;
    for (int i = 0; i < 2; ++i)
        ::fcntl(ends[i], F_SETFD, ::fcntl(ends[i], F_GETFD) | FD_CLOEXEC);
    return true;
}

class PosixChild final : public ChildProcess {
public:
    PosixChild(pid_t pid, int to_child, int from_child)
        : m_pid(pid)
        , m_to(to_child)
        , m_from(from_child)
    {
    }
    ~PosixChild() override
    {
        end();
        close_input();
        if (m_from >= 0)
            ::close(m_from);
        // Waited for, so that nothing of it is left behind: it was told to
        // end, and is made to if it has not by a short while.
        for (int tries = 0; tries < 50; ++tries) {
            int status = 0;
            if (::waitpid(m_pid, &status, WNOHANG) != 0)
                return;
            ::usleep(10000);
        }
        ::kill(m_pid, SIGKILL);
        int status = 0;
        ::waitpid(m_pid, &status, 0);
    }

    bool write(std::span<std::uint8_t const> bytes) override
    {
        int const to = m_to.load();
        if (to < 0)
            return false;
        std::size_t sent = 0;
        while (sent < bytes.size()) {
            ssize_t const wrote = ::write(to, bytes.data() + sent, bytes.size() - sent);
            if (wrote < 0 && errno == EINTR)
                continue;
            if (wrote <= 0)
                return false;
            sent += static_cast<std::size_t>(wrote);
        }
        return true;
    }

    bool read(std::span<std::uint8_t> into) override
    {
        std::size_t had = 0;
        while (had < into.size()) {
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
        int const to = m_to.exchange(-1);
        if (to >= 0)
            ::close(to);
    }

    void end() override
    {
        if (!m_ended.exchange(true))
            ::kill(m_pid, SIGTERM);
    }

private:
    pid_t m_pid;
    std::atomic<int> m_to;
    int m_from;
    std::atomic<bool> m_ended { false };
};

}

std::unique_ptr<ChildProcess> ChildProcess::start(std::string const& program, std::vector<std::string> const& arguments)
{
    int to_child[2];
    int from_child[2];
    if (!private_pipe(to_child))
        return nullptr;
    if (!private_pipe(from_child)) {
        ::close(to_child[0]);
        ::close(to_child[1]);
        return nullptr;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    // Its input and output are the pipes; what it says of its errors goes
    // nowhere.
    posix_spawn_file_actions_adddup2(&actions, to_child[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, from_child[1], STDOUT_FILENO);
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
    std::vector<std::string> words;
    words.push_back(program);
    words.insert(words.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    for (std::string& word : words)
        argv.push_back(word.data());
    argv.push_back(nullptr);
    pid_t pid = 0;
    int const failed = ::posix_spawn(&pid, program.c_str(), &actions, &attributes, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    ::close(to_child[0]);
    ::close(from_child[1]);
    if (failed != 0) {
        ::close(to_child[1]);
        ::close(from_child[0]);
        return nullptr;
    }
    return std::make_unique<PosixChild>(pid, to_child[1], from_child[0]);
}

}
