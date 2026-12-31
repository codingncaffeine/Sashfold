#include "platform/Capture.h"
#include "platform/linux/PulseConnection.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <unistd.h>

// Cameras and microphones that come and go: a camera is a node that appears
// in /dev, and the sound server says when its sources change. Several
// changes close together, as one piece of hardware makes, are told once.

namespace sashfold::platform {

namespace {

using namespace pulse;

constexpr std::chrono::milliseconds settles { 400 };
constexpr std::chrono::seconds server_again { 30 };
constexpr std::uint32_t sources_and_server = 0x0002 | 0x0080;

class Watch final : public CaptureWatch {
public:
    explicit Watch(std::function<void()> changed)
        : m_changed(std::move(changed))
        , m_wake(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK))
        , m_thread([this] { run(); })
    {
    }

    ~Watch() override
    {
        m_stop.store(true);
        std::uint64_t const one = 1;
        [[maybe_unused]] ssize_t const written = ::write(m_wake, &one, sizeof one);
        m_thread.join();
        ::close(m_wake);
    }

private:
    using Clock = std::chrono::steady_clock;

    // The sound server's word on its sources, asked for; none without it.
    std::unique_ptr<Connection> subscribe()
    {
        auto connection = std::make_unique<Connection>(m_wake);
        if (!connection->open() || !connection->greet("Sashfold", "communication", &m_stop, std::chrono::seconds(5)))
            return nullptr;
        std::uint32_t const serial = connection->next_serial();
        Writer request(Command::Subscribe, serial);
        request.u32(sources_and_server);
        connection->send(request.packet());
        return connection->reply_to(serial, &m_stop, std::chrono::seconds(5)) ? std::move(connection) : nullptr;
    }

    // Whether a node of a camera's is among what happened in /dev.
    static bool camera_moved(int events)
    {
        bool moved = false;
        alignas(inotify_event) char buffer[4096];
        for (ssize_t got = 0; (got = ::read(events, buffer, sizeof buffer)) > 0;) {
            for (ssize_t at = 0; at < got;) {
                auto const* const event = reinterpret_cast<inotify_event const*>(buffer + at);
                moved = moved || (event->len > 0 && std::string_view(event->name).starts_with("video"));
                at += static_cast<ssize_t>(sizeof(inotify_event) + event->len);
            }
        }
        return moved;
    }

    void run()
    {
        int const events = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
        if (events >= 0)
            ::inotify_add_watch(events, "/dev", IN_CREATE | IN_DELETE | IN_ATTRIB);
        std::unique_ptr<Connection> server = subscribe();
        Clock::time_point ask_again = Clock::now() + server_again;
        std::optional<Clock::time_point> tell_at;
        while (!m_stop.load()) {
            Clock::time_point const now = Clock::now();
            if (tell_at && now >= *tell_at) {
                tell_at.reset();
                m_changed();
            }
            if (!server && now >= ask_again) {
                server = subscribe();
                ask_again = Clock::now() + server_again;
                if (server)
                    tell_at = Clock::now(); // what it has now may not be what it had
            }
            auto const until = tell_at ? *tell_at : server ? now + std::chrono::hours(1) : ask_again;
            int const wait = static_cast<int>(std::max<long long>(0, std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count()) + 1);
            pollfd fds[3] { { m_wake, POLLIN, 0 }, { events, POLLIN, 0 }, { server ? server->descriptor() : -1, POLLIN, 0 } };
            if (::poll(fds, 3, wait) <= 0 || m_stop.load())
                continue;
            bool moved = fds[1].revents != 0 && camera_moved(events);
            if (server && fds[2].revents != 0) {
                bool const there = server->receive(0);
                while (std::optional<Packet> const packet = server->next()) {
                    Reader reader(packet->payload);
                    moved = moved || (packet->header.channel == command_channel && reader.u32() == static_cast<std::uint32_t>(Command::SubscribeEvent));
                }
                if (!there) {
                    server.reset();
                    moved = true;
                    ask_again = Clock::now() + std::chrono::seconds(2);
                }
            }
            if (moved)
                tell_at = Clock::now() + settles;
        }
        if (events >= 0)
            ::close(events);
    }

    std::function<void()> m_changed;
    int m_wake;
    std::atomic<bool> m_stop { false };
    std::thread m_thread; // the last: it uses the others
};

}

std::unique_ptr<CaptureWatch> watch_capture_devices(std::function<void()> changed)
{
    return std::make_unique<Watch>(std::move(changed));
}

}
