#include "platform/Audio.h"

// Sound on macOS: an output queue of the system's (AudioToolbox), which
// asks for a buffer at a time on a thread of its own and is given what the
// decoders have written into a ring here — or silence, when they are
// behind. The samples are the floats the decoders make; the queue converts
// to whatever the device takes.

#include <AudioToolbox/AudioToolbox.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace sashfold::platform {

namespace {

constexpr int buffer_count = 3;

class QueueDevice final : public AudioDevice {
public:
    QueueDevice(AudioFormat const& format)
        : AudioDevice(format)
        , m_capacity(static_cast<std::size_t>(format.rate) * 5) // five seconds held at most
        , m_ring(m_capacity * format.channels)
        , m_buffer_frames(std::max<std::size_t>(256, format.rate / 50))
    {
    }

    ~QueueDevice() override
    {
        if (m_queue) {
            // Stopped at once, and waited for: no callback runs past here.
            AudioQueueStop(m_queue, true);
            AudioQueueDispose(m_queue, true);
        }
    }

    bool start(std::string& error)
    {
        AudioStreamBasicDescription description {};
        description.mSampleRate = static_cast<Float64>(m_format.rate);
        description.mFormatID = kAudioFormatLinearPCM;
        description.mFormatFlags = static_cast<AudioFormatFlags>(kAudioFormatFlagIsFloat) | static_cast<AudioFormatFlags>(kAudioFormatFlagIsPacked);
        description.mChannelsPerFrame = m_format.channels;
        description.mBitsPerChannel = 32;
        description.mBytesPerFrame = 4 * m_format.channels;
        description.mBytesPerPacket = description.mBytesPerFrame;
        description.mFramesPerPacket = 1;
        if (AudioQueueNewOutput(&description, &QueueDevice::fill, this, nullptr, nullptr, 0, &m_queue) != 0 || !m_queue) {
            error = "the system opened no sound output";
            m_queue = nullptr;
            return false;
        }
        for (int i = 0; i < buffer_count; ++i) {
            AudioQueueBufferRef buffer = nullptr;
            if (AudioQueueAllocateBuffer(m_queue, static_cast<UInt32>(m_buffer_frames * description.mBytesPerFrame), &buffer) != 0 || !buffer) {
                error = "the system gave the sound output no buffers";
                return false;
            }
            m_buffers.push_back(buffer);
        }
        return true;
    }

    std::size_t write(std::span<float const> interleaved) override
    {
        std::size_t taken = 0;
        {
            std::lock_guard const lock(m_mutex);
            std::size_t const frames = interleaved.size() / m_format.channels;
            taken = std::min(frames, m_capacity - m_held);
            std::size_t const channels = m_format.channels;
            std::size_t at = (m_head + m_held) % m_capacity;
            std::size_t left = taken;
            float const* from = interleaved.data();
            while (left > 0) {
                std::size_t const run = std::min(left, m_capacity - at);
                std::memcpy(m_ring.data() + at * channels, from, run * channels * sizeof(float));
                from += run * channels;
                at = (at + run) % m_capacity;
                left -= run;
            }
            m_held += taken;
            m_written += taken;
        }
        // The stream begins to play when it is first given something.
        if (taken > 0 && !m_running.load() && !m_paused.load())
            run();
        return taken;
    }

    std::size_t writable_frames() const override
    {
        std::lock_guard const lock(m_mutex);
        return m_capacity - m_held;
    }

    AudioClock clock() const override
    {
        std::lock_guard const lock(m_mutex);
        AudioClock clock;
        double const rate = static_cast<double>(m_format.rate);
        // What has been handed to the queue is heard a few buffers later;
        // between two hand-overs the time that has passed says how far.
        double handed = static_cast<double>(m_handed_before);
        if (m_running.load() && !m_paused.load()) {
            double const since = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_handed_at).count();
            handed = std::min(static_cast<double>(m_handed), handed + since * rate);
        } else {
            handed = static_cast<double>(m_handed);
        }
        double const in_flight = static_cast<double>(m_buffer_frames * (buffer_count - 1));
        clock.written_seconds = static_cast<double>(m_written) / rate;
        clock.played_seconds = std::max(0.0, handed - in_flight) / rate;
        clock.latency_seconds = clock.written_seconds - clock.played_seconds;
        clock.valid = true;
        return clock;
    }

    void set_paused(bool paused) override
    {
        if (m_paused.exchange(paused) == paused)
            return;
        if (paused) {
            if (m_running.exchange(false))
                AudioQueuePause(m_queue);
        } else {
            bool held = false;
            {
                std::lock_guard const lock(m_mutex);
                held = m_held > 0;
            }
            if (held)
                run();
        }
    }

    void set_volume(double volume) override
    {
        AudioQueueSetParameter(m_queue, kAudioQueueParam_Volume, static_cast<AudioQueueParameterValue>(std::clamp(volume, 0.0, 1.0)));
    }

    void flush() override
    {
        std::lock_guard const lock(m_mutex);
        m_head = 0;
        m_held = 0;
        m_written = 0;
        m_handed = 0;
        m_handed_before = 0;
        m_handed_at = std::chrono::steady_clock::now();
    }

    bool ok() const override { return !m_failed.load(); }

private:
    void run()
    {
        if (m_running.exchange(true))
            return;
        if (!m_primed) {
            m_primed = true;
            for (AudioQueueBufferRef const buffer : m_buffers)
                fill(this, m_queue, buffer);
        }
        if (AudioQueueStart(m_queue, nullptr) != 0)
            m_failed.store(true);
    }

    // The queue's own thread: a buffer has been played and wants filling.
    static void fill(void* user, AudioQueueRef queue, AudioQueueBufferRef buffer)
    {
        auto* const self = static_cast<QueueDevice*>(user);
        std::size_t const channels = self->m_format.channels;
        std::size_t const frames = self->m_buffer_frames;
        auto* const out = static_cast<float*>(buffer->mAudioData);
        std::size_t copied = 0;
        {
            std::lock_guard const lock(self->m_mutex);
            copied = std::min(frames, self->m_held);
            std::size_t left = copied;
            float* to = out;
            while (left > 0) {
                std::size_t const run = std::min(left, self->m_capacity - self->m_head);
                std::memcpy(to, self->m_ring.data() + self->m_head * channels, run * channels * sizeof(float));
                to += run * channels;
                self->m_head = (self->m_head + run) % self->m_capacity;
                left -= run;
            }
            self->m_held -= copied;
            self->m_handed_before = self->m_handed;
            self->m_handed += copied;
            self->m_handed_at = std::chrono::steady_clock::now();
        }
        std::memset(out + copied * channels, 0, (frames - copied) * channels * sizeof(float));
        buffer->mAudioDataByteSize = static_cast<UInt32>(frames * channels * sizeof(float));
        if (AudioQueueEnqueueBuffer(queue, buffer, 0, nullptr) != 0)
            self->m_failed.store(true);
    }

    AudioQueueRef m_queue = nullptr;
    std::vector<AudioQueueBufferRef> m_buffers;
    mutable std::mutex m_mutex;
    std::size_t m_capacity; // frames the ring holds
    std::vector<float> m_ring;
    std::size_t m_buffer_frames;
    std::size_t m_head = 0; // the ring's oldest frame
    std::size_t m_held = 0; // frames in the ring
    std::uint64_t m_written = 0;
    std::uint64_t m_handed = 0; // frames given to the queue
    std::uint64_t m_handed_before = 0; // as it stood before the last buffer
    std::chrono::steady_clock::time_point m_handed_at = std::chrono::steady_clock::now();
    std::atomic<bool> m_running { false };
    std::atomic<bool> m_paused { false };
    std::atomic<bool> m_failed { false };
    bool m_primed = false;
};

}

std::unique_ptr<AudioDevice> AudioDevice::open(AudioFormat const& format, std::string const&, std::string& error)
{
    if (format.rate == 0 || format.channels == 0) {
        error = "a sound format with no rate or no channels";
        return nullptr;
    }
    // The tests' switch: no run of theirs may reach the speakers.
    if (char const* const sound = std::getenv("SASHFOLD_SOUND"); sound && sound[0] == '0' && sound[1] == '\0') {
        error = "sound is turned off (SASHFOLD_SOUND=0)";
        return nullptr;
    }
    auto device = std::make_unique<QueueDevice>(format);
    if (!device->start(error))
        return nullptr;
    return device;
}

}
