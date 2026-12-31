#include "platform/Audio.h"
#include "platform/linux/PulseConnection.h"
#include "platform/SoundClock.h"

#include "core/TraceClock.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/eventfd.h>
#include <sys/time.h>
#include <unistd.h>

// Sound on Linux: the sound server's native protocol over its own socket,
// no client library (the pledge's line, the same one the Wayland window
// keeps). Every current desktop runs a server that speaks it — PipeWire
// answers it as well as PulseAudio itself — and a stream through it mixes
// with the rest of the machine's sound, which the kernel's own interface
// would not.
//
// One thread owns the socket for the stream's life. The engine's threads
// only put samples in a ring and wake it; the window's thread is never in
// this file. The server asks for bytes as its buffer drains, and the thread
// answers out of the ring, so what a decoder produces early is held here
// and not in the server.

namespace sashfold::platform {

namespace {

using namespace pulse;

// What the ring holds before a decoder must wait. A page that plays sound
// decodes it on its own thread, which its scripts keep for seconds at a
// time while a heavy page starts: what is in the ring is what is heard
// meanwhile. (A seek or a pause does not wait for it: the ring is emptied
// at once, and the server holds a fifth of a second.)
constexpr std::size_t ring_seconds_max = 5;
// How often the server is asked where the stream has played to, in turn:
// intervals that share no measure with the blocks a sound device takes
// (multiples of a 375th of a second at 48 kHz), so that the answers fall
// all over a block and some of them just after its step (SoundClock.h).
constexpr int latency_query_ms[] = { 17, 23, 29, 37, 41 };
// How much sound the server is asked to hold. Left to itself it will take
// everything offered — seconds of it — and a seek would then wait for all
// of it to drain; the shipping browsers keep a fifth of a second there and
// the rest on their own side, where it can be thrown away at once.
constexpr double target_buffer_seconds = 0.2;
constexpr double smallest_request_seconds = 0.02;
// How long the server may take to answer before the stream is given up.
constexpr std::chrono::minutes longest_wait { 15 };

std::string environment(char const* name)
{
    char const* const value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
}

class PulseDevice final : public AudioDevice {
public:
    PulseDevice(AudioFormat const& format, std::string name)
        : AudioDevice(format)
        , m_name(std::move(name))
        , m_frame_bytes(sizeof(float) * format.channels)
        , m_ring_frames(static_cast<std::size_t>(format.rate) * ring_seconds_max)
    {
        m_ring.resize(m_ring_frames * format.channels);
        m_wake = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        m_thread = std::thread([this] { run(); });
    }

    ~PulseDevice() override
    {
        m_stop.store(true);
        wake();
        if (m_thread.joinable())
            m_thread.join();
        if (m_wake >= 0)
            ::close(m_wake);
    }

    std::size_t write(std::span<float const> interleaved) override
    {
        std::size_t const channels = m_format.channels;
        if (channels == 0 || interleaved.empty())
            return 0;
        std::size_t taken = 0;
        {
            std::lock_guard<std::mutex> const guard(m_lock);
            std::size_t const room = m_ring_frames - m_held_frames - 1;
            std::size_t const frames = std::min(interleaved.size() / channels, room);
            for (std::size_t i = 0; i < frames * channels; ++i) {
                m_ring[(m_write_at + i) % m_ring.size()] = m_silent ? 0.0f : interleaved[i];
            }
            m_write_at = (m_write_at + frames * channels) % m_ring.size();
            m_held_frames += frames;
            taken = frames;
        }
        if (taken > 0)
            wake();
        return taken;
    }

    std::size_t writable_frames() const override
    {
        std::lock_guard<std::mutex> const guard(m_lock);
        return m_ring_frames - m_held_frames - 1;
    }

    AudioClock clock() const override
    {
        std::lock_guard<std::mutex> const guard(m_lock);
        // What the ring still holds was never handed over, so it is not in
        // these numbers: they are the stream as the server knows it.
        AudioClock said = m_clock;
        if (said.valid) {
            // Where the stream has played to by now, the time since the
            // server's last answer counted in (SoundClock.h): never back,
            // and never past what the server was given — a stream that ran
            // dry stands at its end — unless the server itself says so.
            double const at_most = std::max(said.written_seconds, m_clock.played_seconds);
            m_last_said = std::max(m_last_said, std::min(m_played.played_by(std::chrono::steady_clock::now()), at_most));
            said.played_seconds = m_last_said;
        }
        return said;
    }

    void set_paused(bool paused) override
    {
        std::lock_guard<std::mutex> const guard(m_lock);
        if (m_paused_wanted != paused) {
            m_played.set_paused(paused, std::chrono::steady_clock::now());
            m_paused_wanted = paused;
            m_paused_pending = true;
        }
        wake();
    }

    void set_volume(double volume) override
    {
        std::lock_guard<std::mutex> const guard(m_lock);
        // The element's volume is a linear gain; the server's scale is
        // cubic (its pa_sw_volume_from_linear): a quarter of the gain is
        // 63 % of its normal, not 25 %, which would be 1.6 % of the gain.
        std::uint32_t const scaled = static_cast<std::uint32_t>(std::lround(std::cbrt(std::clamp(volume, 0.0, 1.0)) * volume_normal));
        if (m_volume != scaled) {
            m_volume = scaled;
            m_volume_pending = true;
        }
        wake();
    }

    void flush() override
    {
        std::lock_guard<std::mutex> const guard(m_lock);
        m_held_frames = 0;
        m_write_at = 0;
        m_read_at = 0;
        m_flush_pending = true;
        m_clock = {};
        m_written_frames = 0;
        m_played.reset();
        m_last_said = 0;
        wake();
    }

    bool ok() const override { return !m_failed.load(); }
    std::string const& error() const { return m_error; }

private:
    void wake()
    {
        if (m_wake < 0)
            return;
        std::uint64_t const one = 1;
        [[maybe_unused]] ssize_t const written = ::write(m_wake, &one, sizeof one);
    }

    void fail(std::string why)
    {
        if (m_error.empty())
            m_error = std::move(why);
        m_failed.store(true);
    }

    bool handshake()
    {
        // (Its own thread waits, and gives up when the stream is let go.)
        if (!m_connection->open() || !m_connection->greet(m_name, "video", &m_stop, longest_wait)) {
            fail(m_connection->error());
            return false;
        }
        // The stream itself. The fields are the protocol's, in its order;
        // everything we do not ask to be chosen for us is left invalid so
        // the server sizes its own buffer.
        std::uint8_t const channels = static_cast<std::uint8_t>(m_format.channels);
        std::vector<std::uint8_t> map;
        if (channels == 1) {
            map.push_back(0); // mono
        } else {
            for (std::uint8_t i = 0; i < channels; ++i)
                map.push_back(static_cast<std::uint8_t>(i + 1)); // front left, front right, ...
        }
        double const bytes_a_second = static_cast<double>(m_format.rate) * static_cast<double>(m_frame_bytes);
        std::size_t const target = static_cast<std::size_t>(bytes_a_second * target_buffer_seconds) / m_frame_bytes * m_frame_bytes;
        std::size_t const smallest = static_cast<std::size_t>(bytes_a_second * smallest_request_seconds) / m_frame_bytes * m_frame_bytes;
        std::vector<std::uint32_t> volumes(channels, m_volume);
        std::vector<std::pair<std::string, std::string>> stream_properties {
            { "media.name", m_name },
            { "media.role", "video" },
        };
        std::uint32_t const serial = m_connection->next_serial();
        Writer stream(Command::CreatePlaybackStream, serial);
        stream.sample_spec(SampleFormat::Float32Le, channels, m_format.rate)
            .channel_map(map)
            .u32(invalid_index) // the default sink
            .null_string() // named by nothing
            .u32(static_cast<std::uint32_t>(target * 4)) // maxlength: never more than four targets
            .boolean(false) // not corked: it plays when it has sound
            .u32(static_cast<std::uint32_t>(target)) // tlength: what it holds
            .u32(static_cast<std::uint32_t>(smallest)) // prebuf: it starts on this much
            .u32(static_cast<std::uint32_t>(smallest)) // minreq: the least it asks for
            .u32(0) // synchronised with no other stream
            .cvolume(volumes);
        for (int i = 0; i < 9; ++i)
            stream.boolean(false); // no remap, no remix, no fixing, movable, not muted
        stream.proplist(stream_properties)
            .boolean(true) // the volume above is meant
            .boolean(false) // not asking for its requests early
            .boolean(false) // the mute above is not meant
            .boolean(false) // the machine may still suspend
            .boolean(false) // a suspended sink is not a failure
            .boolean(false) // the volume is the stream's own, not the sink's
            .boolean(false) // not passed through untouched
            .u8(0); // no format of our own to offer: the sample spec says it
        m_connection->send(stream.packet());
        std::optional<std::vector<std::uint8_t>> const created = m_connection->reply_to(serial, &m_stop, longest_wait);
        if (!created) {
            fail(m_connection->error());
            return false;
        }
        Reader reader(*created);
        std::optional<std::uint32_t> const index = reader.u32();
        std::optional<std::uint32_t> const sink_input = reader.u32();
        std::optional<std::uint32_t> const missing = reader.u32();
        if (!index || !sink_input || !missing) {
            fail("the sound server's answer made no sense");
            return false;
        }
        m_stream = *index;
        m_sink_input = *sink_input;
        {
            std::lock_guard<std::mutex> const guard(m_lock);
            m_credit_bytes = *missing;
        }
        return true;
    }

    // Hands the server as many bytes as it has asked for and the ring holds.
    void feed()
    {
        for (;;) {
            std::vector<float> samples;
            {
                std::lock_guard<std::mutex> const guard(m_lock);
                std::size_t const frames = std::min(m_held_frames, m_credit_bytes / m_frame_bytes);
                if (frames == 0)
                    return;
                samples.resize(frames * m_format.channels);
                for (std::size_t i = 0; i < samples.size(); ++i)
                    samples[i] = m_ring[(m_read_at + i) % m_ring.size()];
                m_read_at = (m_read_at + samples.size()) % m_ring.size();
                m_held_frames -= frames;
                m_credit_bytes -= frames * m_frame_bytes;
                m_written_frames += frames;
                m_clock.written_seconds = static_cast<double>(m_written_frames) / static_cast<double>(m_format.rate);
            }
            std::span<std::uint8_t const> const bytes(reinterpret_cast<std::uint8_t const*>(samples.data()), samples.size() * sizeof(float));
            m_connection->send(block_packet(m_stream, bytes));
        }
    }

    void ask_for_latency()
    {
        ::timeval now {};
        ::gettimeofday(&now, nullptr);
        m_latency_serial = m_connection->next_serial();
        Writer query(Command::GetPlaybackLatency, m_latency_serial);
        query.u32(m_stream).timeval(static_cast<std::uint32_t>(now.tv_sec), static_cast<std::uint32_t>(now.tv_usec));
        m_connection->send(query.packet());
    }

    void handle(Packet const& packet)
    {
        if (packet.header.channel != command_channel)
            return;
        Reader reader(packet.payload);
        std::optional<std::uint32_t> const command = reader.u32();
        std::optional<std::uint32_t> const serial = reader.u32();
        if (!command || !serial)
            return;
        switch (static_cast<Command>(*command)) {
        case Command::Request: {
            std::optional<std::uint32_t> const stream = reader.u32();
            std::optional<std::uint32_t> const bytes = reader.u32();
            if (stream && *stream == m_stream && bytes) {
                std::lock_guard<std::mutex> const guard(m_lock);
                m_credit_bytes += *bytes;
            }
            break;
        }
        case Command::PlaybackStreamKilled:
            fail("the sound server ended the stream");
            break;
        case Command::Reply: {
            if (*serial != m_latency_serial)
                break;
            // Sink latency, then the source's, whether it plays, the two
            // times, and where the server has read to and we have written.
            std::optional<std::uint64_t> const sink_latency = reader.u64();
            reader.u64();
            reader.boolean();
            reader.skip();
            reader.skip();
            std::optional<std::uint64_t> const write_index = reader.u64();
            std::optional<std::uint64_t> const read_index = reader.u64();
            if (!reader.ok() || !sink_latency || !write_index || !read_index)
                break;
            double const per_second = static_cast<double>(m_format.rate) * static_cast<double>(m_frame_bytes);
            double const played = static_cast<double>(static_cast<std::int64_t>(*read_index)) / per_second;
            double const written = static_cast<double>(static_cast<std::int64_t>(*write_index)) / per_second;
            std::lock_guard<std::mutex> const guard(m_lock);
            double const heard = std::max(0.0, played - static_cast<double>(*sink_latency) / 1e6);
            auto const now = std::chrono::steady_clock::now();
            if (m_trace) {
                char line[240];
                std::snprintf(line, sizeof line, "audio: %sthe server says heard %.4f s (read to %.4f, %.1f ms in its sink), the clock had %.4f (%+.1f ms), %s\n",
                    trace_stamp().c_str(), heard, played, static_cast<double>(*sink_latency) / 1e3, m_played.played_by(now),
                    (heard - m_played.played_by(now)) * 1e3, m_played.running() ? "running" : "standing");
                std::fputs(line, stderr);
            }
            m_played.take_answer(heard, now);
            m_clock.played_seconds = heard;
            m_clock.latency_seconds = std::max(0.0, written - heard);
            m_clock.valid = true;
            break;
        }
        case Command::Error:
            fail("the sound server refused a request");
            break;
        default:
            break;
        }
    }

    void run()
    {
        m_connection.emplace(m_wake);
        if (!handshake())
            return;
        auto next_query = std::chrono::steady_clock::now();
        std::size_t queries = 0;
        while (!m_stop.load() && !m_failed.load()) {
            bool paused = false;
            bool volume = false;
            bool flushed = false;
            std::uint32_t wanted_volume = 0;
            bool wanted_paused = false;
            {
                std::lock_guard<std::mutex> const guard(m_lock);
                paused = std::exchange(m_paused_pending, false);
                volume = std::exchange(m_volume_pending, false);
                flushed = std::exchange(m_flush_pending, false);
                wanted_volume = m_volume;
                wanted_paused = m_paused_wanted;
            }
            if (flushed) {
                Writer flush_request(Command::FlushPlaybackStream, m_connection->next_serial());
                flush_request.u32(m_stream);
                m_connection->send(flush_request.packet());
            }
            if (paused) {
                Writer cork(Command::CorkPlaybackStream, m_connection->next_serial());
                cork.u32(m_stream).boolean(wanted_paused);
                m_connection->send(cork.packet());
            }
            if (volume) {
                std::vector<std::uint32_t> const volumes(m_format.channels, wanted_volume);
                Writer set_volume(Command::SetSinkInputVolume, m_connection->next_serial());
                set_volume.u32(m_sink_input).cvolume(volumes);
                m_connection->send(set_volume.packet());
            }
            feed();
            if (!m_connection->flush())
                break;
            auto const now = std::chrono::steady_clock::now();
            if (now >= next_query) {
                next_query = now + std::chrono::milliseconds(latency_query_ms[queries++ % std::size(latency_query_ms)]);
                ask_for_latency();
                if (!m_connection->flush())
                    break;
            }
            // Until the server says something, there is something for it,
            // or the next asking is due.
            auto const until_query = std::chrono::duration_cast<std::chrono::milliseconds>(next_query - now).count();
            if (!m_connection->receive(static_cast<int>(std::clamp<long long>(until_query + 1, 1, 20))))
                break;
            while (std::optional<Packet> const packet = m_connection->next())
                handle(*packet);
        }
        if (!m_connection->error().empty())
            fail(m_connection->error());
        m_connection->close();
    }

    std::string m_name;
    std::size_t m_frame_bytes;
    std::size_t m_ring_frames;
    // SASHFOLD_MEDIA_SILENT=1: the stream is opened, timed and fed as any
    // other, and every sample handed to the server is silence — the real
    // device and its clock under a test that nobody is to hear.
    bool const m_silent = !environment("SASHFOLD_MEDIA_SILENT").empty() && environment("SASHFOLD_MEDIA_SILENT") != "0";
    // SASHFOLD_AUDIO_TRACE=1: a line on stderr for each answer the server
    // gives about where the stream has played to, beside what the clock had.
    bool const m_trace = environment("SASHFOLD_AUDIO_TRACE") == "1";

    mutable std::mutex m_lock;
    std::vector<float> m_ring;
    std::size_t m_write_at = 0;
    std::size_t m_read_at = 0;
    std::size_t m_held_frames = 0;
    std::size_t m_credit_bytes = 0;
    std::uint64_t m_written_frames = 0;
    AudioClock m_clock;
    // Where the stream has played to between the server's answers, and the
    // last reading given out.
    SoundClock m_played;
    mutable double m_last_said = 0;
    std::uint32_t m_volume = volume_normal;
    bool m_volume_pending = false;
    bool m_paused_wanted = false;
    bool m_paused_pending = false;
    bool m_flush_pending = false;

    int m_wake = -1;
    std::optional<Connection> m_connection; // the thread's
    std::uint32_t m_latency_serial = 0xFFFFFFFFu;
    std::uint32_t m_stream = 0;
    std::uint32_t m_sink_input = 0;
    std::string m_error;
    std::atomic<bool> m_failed { false };
    std::atomic<bool> m_stop { false };
    std::thread m_thread;
};

}

std::unique_ptr<AudioDevice> AudioDevice::open(AudioFormat const& format, std::string const& name, std::string& error)
{
    if (format.channels == 0 || format.channels > 8 || format.rate < 4000 || format.rate > 384000) {
        error = "that sample rate or channel count is not one a stream can carry";
        return nullptr;
    }
    if (server_path().empty()) {
        error = "no sound server socket is named by the environment";
        return nullptr;
    }
    return std::make_unique<PulseDevice>(format, name);
}

}
