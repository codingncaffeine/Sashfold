#include "platform/linux/CaptureLinux.h"
#include "platform/linux/PulseConnection.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include <sys/eventfd.h>
#include <unistd.h>

// Microphones on Linux: a recording stream of the sound server's, over the
// same protocol as the sound that is played (AudioPulse.cpp). The stream
// belongs to the source it was opened on. When that goes, so does the
// stream, rather than the server moving it to another microphone that
// nobody chose.

namespace sashfold::platform {

namespace {

using namespace pulse;

constexpr unsigned recorded_rate = 48000;
constexpr std::chrono::seconds answer_wait { 5 };
// The server's own name for what its default output plays.
constexpr std::string_view default_monitor = "@DEFAULT_MONITOR@";
// How much sound the server gathers before it is handed over.
constexpr unsigned fragments_a_second = 100;

std::string value_of(std::vector<std::pair<std::string, std::string>> const& properties, std::string_view key)
{
    for (auto const& [name, value] : properties) {
        if (name == key)
            return value;
    }
    return {};
}

class PulseMicrophone final : public Microphone {
public:
    PulseMicrophone(std::string source, unsigned channels, std::shared_ptr<Microphone> played)
        : m_source(std::move(source))
        , m_channels(channels)
        , m_played(std::move(played))
        , m_wake(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK))
        , m_connection(m_wake)
        , m_ring(std::size_t { recorded_rate } * channels)
    {
    }

    ~PulseMicrophone() override
    {
        m_stop.store(true);
        std::uint64_t const one = 1;
        [[maybe_unused]] ssize_t const written = ::write(m_wake, &one, sizeof one);
        if (m_thread.joinable())
            m_thread.join();
        m_connection.close();
        if (m_wake >= 0)
            ::close(m_wake);
    }

    // Opens the stream, waiting for the server, and then listens to it from
    // a thread of its own.
    bool start(std::string& error)
    {
        if (!m_connection.open() || !m_connection.greet("Sashfold", "communication", nullptr, answer_wait) || !create()) {
            error = m_connection.error().empty() ? "the sound server's answer made no sense" : m_connection.error();
            return false;
        }
        m_thread = std::thread([this] { run(); });
        return true;
    }

    unsigned rate() const override { return recorded_rate; }
    unsigned channels() const override { return m_channels; }
    bool ok() const override { return !m_failed.load(); }
    std::shared_ptr<Microphone> played() const override { return m_played; }

    std::uint64_t recorded() const override
    {
        std::lock_guard<std::mutex> const guard(m_lock);
        return m_recorded;
    }

    std::size_t read(std::uint64_t& at, std::span<float> interleaved) override
    {
        std::lock_guard<std::mutex> const guard(m_lock);
        std::uint64_t const oldest = m_recorded > recorded_rate ? m_recorded - recorded_rate : 0;
        at = std::clamp(at, oldest, m_recorded);
        std::size_t const frames = static_cast<std::size_t>(std::min<std::uint64_t>(m_recorded - at, interleaved.size() / m_channels));
        for (std::size_t i = 0; i < frames; ++i, ++at) {
            for (unsigned c = 0; c < m_channels; ++c)
                interleaved[i * m_channels + c] = m_ring[static_cast<std::size_t>(at % recorded_rate) * m_channels + c];
        }
        return frames;
    }

private:
    bool create()
    {
        std::uint32_t const serial = m_connection.next_serial();
        std::vector<std::uint8_t> const map = m_channels == 1 ? std::vector<std::uint8_t> { 0 } : std::vector<std::uint8_t> { 1, 2 };
        std::vector<std::pair<std::string, std::string>> const properties {
            { "media.name", m_source == default_monitor ? "Echo cancellation" : "Recording for a page" },
            { "media.role", "communication" },
        };
        std::vector<std::uint32_t> const volumes(m_channels, volume_normal);
        std::uint32_t const fragment = static_cast<std::uint32_t>(recorded_rate / fragments_a_second * m_channels * sizeof(float));
        Writer stream(Command::CreateRecordStream, serial);
        stream.sample_spec(SampleFormat::Float32Le, static_cast<std::uint8_t>(m_channels), recorded_rate)
            .channel_map(map)
            .u32(invalid_index) // the source is named, not numbered
            .string(m_source)
            .u32(invalid_index) // maxlength: the server's own
            .boolean(false) // not corked
            .u32(fragment);
        for (int i = 0; i < 5; ++i)
            stream.boolean(false); // no remap, no remix, no fixing of format, rate or channels
        stream.boolean(m_source != default_monitor) // a microphone's is never moved to another source
            .boolean(false) // the rate stays
            .boolean(false) // no peak detection
            .boolean(true) // the source's own latency brought down to the fragment
            .proplist(properties)
            .u32(invalid_index) // not one stream's sound, the source's
            .boolean(false) // no early requests
            .boolean(false) // the machine may still suspend
            .boolean(false) // a suspended source is not a failure
            .u8(0) // no format of our own to offer
            .cvolume(volumes)
            .boolean(false) // not muted
            .boolean(false) // the volume above is not meant
            .boolean(false) // nor the mute
            .boolean(false) // the volume is the stream's own
            .boolean(false); // not passed through untouched
        m_connection.send(stream.packet());
        std::optional<std::vector<std::uint8_t>> const created = m_connection.reply_to(serial, nullptr, answer_wait);
        if (!created)
            return false;
        std::optional<std::uint32_t> const index = Reader(*created).u32();
        m_stream = index.value_or(0);
        return index.has_value();
    }

    void take(std::vector<std::uint8_t> const& bytes)
    {
        std::size_t const frames = bytes.size() / (sizeof(float) * m_channels);
        std::lock_guard<std::mutex> const guard(m_lock);
        for (std::size_t i = 0; i < frames; ++i, ++m_recorded) {
            std::memcpy(&m_ring[static_cast<std::size_t>(m_recorded % recorded_rate) * m_channels], bytes.data() + i * sizeof(float) * m_channels,
                sizeof(float) * m_channels);
        }
    }

    void run()
    {
        bool alive = true;
        while (alive && !m_stop.load()) {
            while (std::optional<Packet> const packet = m_connection.next()) {
                if (packet->header.channel == m_stream) {
                    take(packet->payload);
                } else if (packet->header.channel == command_channel) {
                    Reader reader(packet->payload);
                    if (reader.u32() == static_cast<std::uint32_t>(Command::RecordStreamKilled))
                        alive = false;
                }
            }
            alive = alive && m_connection.flush() && m_connection.receive(1000);
        }
        if (!m_stop.load())
            m_failed.store(true);
    }

    std::string m_source;
    unsigned m_channels;
    std::shared_ptr<Microphone> m_played; // a recording of what the default loudspeakers play
    int m_wake;
    Connection m_connection; // the opener's, then the thread's
    std::uint32_t m_stream = 0;

    mutable std::mutex m_lock;
    std::vector<float> m_ring; // the last second
    std::uint64_t m_recorded = 0; // frames

    std::atomic<bool> m_failed { false };
    std::atomic<bool> m_stop { false };
    std::thread m_thread;
};

// Every source the server has, those that repeat what a device plays among
// them, which have no group.
std::vector<CaptureDevice> sources()
{
    std::vector<CaptureDevice> found;
    Connection connection;
    if (!connection.open() || !connection.greet("Sashfold", "communication", nullptr, answer_wait))
        return found;
    auto const ask = [&connection](Command command) {
        std::uint32_t const serial = connection.next_serial();
        connection.send(Writer(command, serial).packet());
        return connection.reply_to(serial, nullptr, answer_wait);
    };
    std::string preferred;
    if (std::optional<std::vector<std::uint8_t>> const server = ask(Command::GetServerInfo)) {
        // The package, its version, the user and the host; how it mixes;
        // the default sink; and the default source.
        Reader reader(*server);
        for (int i = 0; i < 6; ++i)
            reader.skip();
        preferred = reader.string().value_or("");
    }
    std::optional<std::vector<std::uint8_t>> const sources = ask(Command::GetSourceInfoList);
    if (!sources)
        return found;
    Reader reader(*sources);
    while (reader.ok() && reader.remaining() > 0) {
        CaptureDevice device;
        device.kind = CaptureDevice::Kind::Microphone;
        reader.u32();
        device.id = reader.string().value_or("");
        device.label = reader.string().value_or("");
        std::optional<Reader::SampleSpec> const spec = reader.sample_spec();
        for (int i = 0; i < 4; ++i)
            reader.skip(); // the channels' places, the module, the volume, the mute
        bool const monitor = reader.u32().value_or(invalid_index) != invalid_index;
        for (int i = 0; i < 4; ++i)
            reader.skip(); // the sink's name, the latency, the driver, the flags
        std::vector<std::pair<std::string, std::string>> const properties = reader.proplist();
        for (int i = 0; i < 5; ++i)
            reader.skip(); // the latency asked for, the base volume, the state, the steps, the card
        std::uint32_t const ports = reader.u32().value_or(0);
        for (std::uint32_t port = 0; port < ports && reader.ok(); ++port) {
            for (int i = 0; i < 6; ++i)
                reader.skip(); // name, words, priority, whether it is plugged in, its group, its type
        }
        reader.skip(); // the port in use
        std::uint8_t const formats = reader.u8().value_or(0);
        for (std::uint8_t i = 0; i < formats && reader.ok(); ++i)
            reader.skip();
        if (!reader.ok() || !spec)
            break;
        if (device.label.empty())
            device.label = device.id;
        std::string const path = value_of(properties, "sysfs.path");
        device.group = path.empty() ? value_of(properties, "device.bus_path") : hardware_of(path.starts_with("/sys") ? path : "/sys" + path);
        if (device.group.empty())
            device.group = device.id;
        if (monitor || value_of(properties, "device.class") == "monitor")
            device.group.clear();
        device.preferred = device.id == preferred;
        device.rate = recorded_rate;
        device.channels = std::clamp<unsigned>(spec->channels, 1, 2);
        device.latency = 2.0 / fragments_a_second;
        found.push_back(std::move(device));
    }
    return found;
}

}

std::vector<CaptureDevice> pulse_microphones()
{
    std::vector<CaptureDevice> found = sources();
    bool const echo = std::any_of(found.begin(), found.end(), [](CaptureDevice const& device) { return device.group.empty(); });
    for (CaptureDevice& device : found) {
        device.voice = true;
        device.echo = echo;
    }
    std::erase_if(found, [](CaptureDevice const& device) { return device.group.empty(); });
    std::stable_partition(found.begin(), found.end(), [](CaptureDevice const& device) { return device.preferred; });
    return found;
}

std::shared_ptr<Microphone> open_system_microphone(std::string const& id, std::string& error)
{
    std::vector<CaptureDevice> const known = sources();
    auto const source = std::find_if(known.begin(), known.end(), [&id](CaptureDevice const& device) { return device.id == id; });
    if (source == known.end()) {
        // (Some servers give a stream on a source that is not there, and it is silent.)
        error = "the microphone is not there any more";
        return nullptr;
    }
    // As many channels as it has, to two: a microphone that is one is not
    // handed over as a pair of the same.
    std::shared_ptr<PulseMicrophone> played;
    if (std::any_of(known.begin(), known.end(), [](CaptureDevice const& device) { return device.group.empty(); })) {
        played = std::make_shared<PulseMicrophone>(std::string(default_monitor), 1, nullptr);
        std::string ignored;
        if (!played->start(ignored))
            played.reset();
    }
    auto microphone = std::make_shared<PulseMicrophone>(id, source->channels, std::move(played));
    if (!microphone->start(error))
        return nullptr;
    return microphone;
}

}
