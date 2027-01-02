#include "platform/linux/PageProcess.h"

#include "platform/Confine.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace sashfold::platform {

Descriptor& Descriptor::operator=(Descriptor&& other) noexcept
{
    if (this != &other) {
        if (m_file >= 0)
            ::close(m_file);
        m_file = other.release();
    }
    return *this;
}

Descriptor::~Descriptor()
{
    if (m_file >= 0)
        ::close(m_file);
}

// --- The pipe ---

namespace {

// Before each message: how long it is, and how many files are beside it.
struct Header {
    std::uint32_t length = 0;
    std::uint32_t files = 0;
};

// As much as the socket takes of the bytes, with the files beside the first of
// them. -1 when it takes nothing, and errno says why.
ssize_t send_some(int socket, std::span<std::uint8_t const> bytes, std::span<int const> files, int flags)
{
    iovec part { const_cast<std::uint8_t*>(bytes.data()), bytes.size() };
    msghdr message {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(MessagePipe::most_files * sizeof(int))] {};
    if (!files.empty()) {
        message.msg_control = control;
        message.msg_controllen = CMSG_SPACE(files.size_bytes());
        cmsghdr* const header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(files.size_bytes());
        std::memcpy(CMSG_DATA(header), files.data(), files.size_bytes());
    }
    ssize_t sent = -1;
    while ((sent = ::sendmsg(socket, &message, MSG_NOSIGNAL | flags)) < 0 && errno == EINTR) { }
    return sent;
}

// As much as has come, waited for, and the files that came with it. 0 at the
// end; -1 as well when more files came than there can be.
ssize_t receive_some(int socket, std::span<std::uint8_t> into, std::deque<Descriptor>& files)
{
    iovec part { into.data(), into.size() };
    msghdr message {};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(MessagePipe::most_files * sizeof(int))] {};
    message.msg_control = control;
    message.msg_controllen = sizeof control;
    ssize_t got = -1;
    while ((got = ::recvmsg(socket, &message, MSG_CMSG_CLOEXEC)) < 0 && errno == EINTR) { }
    if (got < 0)
        return got;
    for (cmsghdr* header = CMSG_FIRSTHDR(&message); header != nullptr; header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS)
            continue;
        std::size_t const count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (std::size_t i = 0; i < count; ++i) {
            int file = -1;
            std::memcpy(&file, CMSG_DATA(header) + i * sizeof(int), sizeof file);
            files.emplace_back(file);
        }
    }
    if ((message.msg_flags & MSG_CTRUNC) != 0 || files.size() > MessagePipe::most_files)
        return -1;
    return got;
}

}

struct MessagePipe::State {
    explicit State(Descriptor end)
        : socket(std::move(end))
    {
    }

    struct Waiting {
        std::vector<std::uint8_t> bytes;
        std::size_t sent = 0;
        std::vector<Descriptor> files; // until the first of the bytes has gone
    };

    Descriptor socket;
    std::atomic<bool> over { false };
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Waiting> waiting;
    std::size_t bytes_waiting = 0;
    bool closing = false;
    std::thread sender; // made when something first has to wait
    std::deque<Descriptor> files_come; // receive()'s alone

    void finish()
    {
        if (!over.exchange(true))
            ::shutdown(socket.get(), SHUT_RDWR);
    }

    void send_waiting()
    {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            wake.wait(lock, [this] { return closing || !waiting.empty(); });
            if (closing)
                return;
            Waiting& one = waiting.front(); // (only this thread takes it away)
            lock.unlock();
            std::vector<int> files;
            for (Descriptor const& file : one.files)
                files.push_back(file.get());
            ssize_t const sent = send_some(socket.get(), std::span(one.bytes).subspan(one.sent), files, 0);
            lock.lock();
            if (sent <= 0) {
                finish();
                waiting.clear();
                bytes_waiting = 0;
                return;
            }
            one.files.clear();
            one.sent += static_cast<std::size_t>(sent);
            bytes_waiting -= static_cast<std::size_t>(sent);
            if (one.sent == one.bytes.size())
                waiting.pop_front();
        }
    }

    bool read_all(std::span<std::uint8_t> into)
    {
        for (std::size_t had = 0; had < into.size();) {
            ssize_t const got = receive_some(socket.get(), into.subspan(had), files_come);
            if (got <= 0)
                return false;
            had += static_cast<std::size_t>(got);
        }
        return true;
    }
};

std::optional<std::pair<Descriptor, Descriptor>> MessagePipe::ends()
{
    int both[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, both) != 0)
        return std::nullopt;
    return std::make_pair(Descriptor(both[0]), Descriptor(both[1]));
}

MessagePipe::MessagePipe(Descriptor end)
    : m_state(std::make_unique<State>(std::move(end)))
{
}

MessagePipe::~MessagePipe()
{
    {
        std::lock_guard<std::mutex> const lock(m_state->mutex);
        m_state->closing = true;
    }
    m_state->finish(); // a send that waits returns
    m_state->wake.notify_one();
    if (m_state->sender.joinable())
        m_state->sender.join();
}

bool MessagePipe::send(std::span<std::uint8_t const> bytes, std::span<int const> files)
{
    if (bytes.size() > longest_message || files.size() > most_files)
        return false;
    State::Waiting one;
    Header const header { static_cast<std::uint32_t>(bytes.size()), static_cast<std::uint32_t>(files.size()) };
    one.bytes.resize(sizeof header + bytes.size());
    std::memcpy(one.bytes.data(), &header, sizeof header);
    std::ranges::copy(bytes, one.bytes.begin() + sizeof header);

    std::lock_guard<std::mutex> const lock(m_state->mutex);
    if (m_state->over || m_state->closing)
        return false;
    if (m_state->waiting.empty()) {
        // Most go at once, from here.
        ssize_t const sent = send_some(m_state->socket.get(), one.bytes, files, MSG_DONTWAIT);
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            m_state->finish();
            return false;
        }
        one.sent = static_cast<std::size_t>(std::max<ssize_t>(sent, 0));
        if (one.sent == one.bytes.size())
            return true;
    }
    std::size_t const left = one.bytes.size() - one.sent;
    if (m_state->bytes_waiting + left > most_waiting) {
        m_state->finish();
        return false;
    }
    if (one.sent == 0) {
        for (int const file : files) {
            int const kept = ::fcntl(file, F_DUPFD_CLOEXEC, 0);
            if (kept < 0) {
                m_state->finish();
                return false;
            }
            one.files.emplace_back(kept);
        }
    }
    m_state->bytes_waiting += left;
    m_state->waiting.push_back(std::move(one));
    if (!m_state->sender.joinable())
        m_state->sender = std::thread([state = m_state.get()] { state->send_waiting(); });
    m_state->wake.notify_one();
    return true;
}

std::optional<MessagePipe::Message> MessagePipe::receive()
{
    Header header;
    if (!m_state->read_all({ reinterpret_cast<std::uint8_t*>(&header), sizeof header }) || header.length > longest_message
        || header.files > m_state->files_come.size()) {
        m_state->finish();
        return std::nullopt;
    }
    Message message;
    for (std::uint32_t i = 0; i < header.files; ++i) {
        message.files.push_back(std::move(m_state->files_come.front()));
        m_state->files_come.pop_front();
    }
    // Made longer as the bytes come: a length is only the other end's word.
    constexpr std::size_t step = std::size_t { 1 } << 20;
    while (message.bytes.size() < header.length) {
        std::size_t const had = message.bytes.size();
        message.bytes.resize(had + std::min(std::max(step, had), header.length - had));
        if (!m_state->read_all(std::span(message.bytes).subspan(had))) {
            m_state->finish();
            return std::nullopt;
        }
    }
    return message;
}

void MessagePipe::end() { m_state->finish(); }

// --- The process that page processes come from ---

namespace {

constexpr char start_word = 'P';
constexpr char end_word = 'E';

struct Request {
    char what = 0;
    pid_t page = 0;
};

int g_starter = -1;
std::mutex g_asking;

[[noreturn]] void be_a_page(std::function<void(MessagePipe&)> const& page, std::vector<std::string> const& readable, Descriptor end)
{
    // It goes with the one it came from, whatever it is doing then.
    ::prctl(PR_SET_PDEATHSIG, SIGKILL);
    std::string why_not;
    if (confine_page(readable, &why_not)) {
        MessagePipe pipe(std::move(end));
        page(pipe);
    } else {
        std::string const said = "a page's process could not be confined and ended: " + why_not + "\n";
        [[maybe_unused]] ssize_t const wrote = ::write(STDERR_FILENO, said.data(), said.size());
    }
    ::_exit(0);
}

[[noreturn]] void serve(int socket, std::function<void(MessagePipe&)> const& page, std::vector<std::string> const& readable)
{
    std::map<pid_t, bool> running;
    std::deque<Descriptor> files;
    for (;;) {
        for (auto one = running.begin(); one != running.end();) {
            int status = 0;
            one = ::waitpid(one->first, &status, WNOHANG) != 0 ? running.erase(one) : std::next(one);
        }
        pollfd waited { socket, POLLIN, 0 };
        if (::poll(&waited, 1, running.empty() ? -1 : 1000) <= 0)
            continue;
        Request asked;
        ssize_t const got = receive_some(socket, { reinterpret_cast<std::uint8_t*>(&asked), sizeof asked }, files);
        if (got <= 0)
            break; // the browser has gone, and what came from here goes too
        if (got != static_cast<ssize_t>(sizeof asked)) {
            files.clear();
            continue;
        }
        if (asked.what == end_word) {
            // (Only one that came from here and was not waited for yet: the
            // number is still its own.)
            if (running.contains(asked.page))
                ::kill(asked.page, SIGKILL);
        } else if (asked.what == start_word && files.size() == 1) {
            Descriptor end = std::move(files.front());
            pid_t const pid = ::fork();
            if (pid == 0) {
                ::close(socket);
                files.clear();
                be_a_page(page, readable, std::move(end));
            }
            if (pid > 0)
                running.emplace(pid, true);
            while (::send(socket, &pid, sizeof pid, MSG_NOSIGNAL) < 0 && errno == EINTR) { }
        }
        files.clear();
    }
    for (auto const& [pid, runs] : running)
        ::kill(pid, SIGKILL);
    ::_exit(0);
}

class StartedPage final : public PageProcess {
public:
    StartedPage(pid_t pid, Descriptor end)
        : m_pid(pid)
        , m_pipe(std::move(end))
    {
    }
    ~StartedPage() override
    {
        m_pipe.end();
        Request const asked { end_word, m_pid };
        std::lock_guard<std::mutex> const lock(g_asking);
        while (::send(g_starter, &asked, sizeof asked, MSG_NOSIGNAL) < 0 && errno == EINTR) { }
    }
    MessagePipe& pipe() override { return m_pipe; }
    pid_t number() const override { return m_pid; }

private:
    pid_t m_pid;
    MessagePipe m_pipe;
};

}

bool split_off_page_starter(std::function<void(MessagePipe&)> page, std::vector<std::string> readable, std::function<void()> ready)
{
    int ends[2];
    if (g_starter >= 0 || !page_processes_possible() || ::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ends) != 0)
        return false;
    pid_t const pid = ::fork();
    if (pid < 0) {
        ::close(ends[0]);
        ::close(ends[1]);
        return false;
    }
    if (pid == 0) {
        ::close(ends[0]);
        // What a page has to say of a fault goes where the browser's does;
        // there is nothing for it to read.
        if (int const nowhere = ::open("/dev/null", O_RDWR | O_CLOEXEC); nowhere >= 0)
            ::dup2(nowhere, STDIN_FILENO);
        if (ready)
            ready();
        serve(ends[1], page, readable);
    }
    ::close(ends[1]);
    g_starter = ends[0];
    return true;
}

std::unique_ptr<PageProcess> start_page_process()
{
    if (g_starter < 0)
        return nullptr;
    std::optional<std::pair<Descriptor, Descriptor>> ends = MessagePipe::ends();
    if (!ends)
        return nullptr;
    Request const asked { start_word, 0 };
    int const theirs = ends->second.get();
    pid_t pid = -1;
    {
        std::lock_guard<std::mutex> const lock(g_asking);
        if (send_some(g_starter, { reinterpret_cast<std::uint8_t const*>(&asked), sizeof asked }, { &theirs, 1 }, 0) != static_cast<ssize_t>(sizeof asked))
            return nullptr;
        ssize_t got = -1;
        while ((got = ::recv(g_starter, &pid, sizeof pid, 0)) < 0 && errno == EINTR) { }
        if (got != static_cast<ssize_t>(sizeof pid) || pid <= 0)
            return nullptr;
    }
    return std::make_unique<StartedPage>(pid, std::move(ends->first));
}

}
