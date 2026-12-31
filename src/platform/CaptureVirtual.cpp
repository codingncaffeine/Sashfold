#include "platform/Capture.h"

#include <algorithm>
#include <cmath>
#include <numbers>

// Cameras and microphones that are not there (Capture.h): what a headless
// run and the tests capture from. Everything follows the clock the caller
// gives, so the same run sees the same pictures and hears the same sound.

namespace sashfold::platform {

namespace {

constexpr double tone_hz = 440;
constexpr double tone_level = 0.1;
constexpr unsigned microphone_rate = 48000;
constexpr std::uint64_t ring_frames = microphone_rate * 2;

class VirtualCamera final : public Camera {
public:
    VirtualCamera(CameraMode const& mode, Color ground, std::function<double()> now_ms)
        : m_mode(mode)
        , m_ground(ground)
        , m_now(std::move(now_ms))
        , m_opened(m_now())
    {
    }

    Frame latest() override
    {
        auto const serial = static_cast<std::uint64_t>(std::max(0.0, m_now() - m_opened) * m_mode.rate / 1000) + 1;
        if (serial != m_frame.serial) {
            // A bar that crosses the card once every two seconds.
            auto picture = std::make_shared<Bitmap>(m_mode.width, m_mode.height, m_ground);
            int const bar = std::max(1, m_mode.width / 16);
            double const turn = std::fmod(static_cast<double>(serial) / (m_mode.rate * 2), 1.0);
            int const left = static_cast<int>(turn * (m_mode.width - bar));
            picture->fill_rect(Rect { left, 0, bar, m_mode.height }, Color::rgb(255, 255, 255));
            m_frame = { std::move(picture), serial };
        }
        return m_frame;
    }

    CameraMode mode() const override { return m_mode; }
    bool ok() const override { return true; }

private:
    CameraMode m_mode;
    Color m_ground;
    std::function<double()> m_now;
    double m_opened;
    Frame m_frame;
};

class VirtualMicrophone final : public Microphone {
public:
    VirtualMicrophone(unsigned channels, std::function<double()> now_ms)
        : m_channels(channels)
        , m_now(std::move(now_ms))
        , m_opened(m_now())
    {
    }

    unsigned rate() const override { return microphone_rate; }
    unsigned channels() const override { return m_channels; }
    std::uint64_t recorded() const override
    {
        return static_cast<std::uint64_t>(std::max(0.0, m_now() - m_opened) * microphone_rate / 1000);
    }

    std::size_t read(std::uint64_t& at, std::span<float> interleaved) override
    {
        std::uint64_t const end = recorded();
        at = std::min(at, end);
        if (end - at > ring_frames)
            at = end - ring_frames;
        std::size_t const frames = std::min<std::size_t>(end - at, interleaved.size() / m_channels);
        for (std::size_t i = 0; i < frames; ++i) {
            // The tone's cycle divides a second evenly: counted from there,
            // the phase stays exact however long the recording is.
            double const phase = static_cast<double>((at + i) % microphone_rate) / microphone_rate;
            auto const sample = static_cast<float>(tone_level * std::sin(2 * std::numbers::pi * tone_hz * phase));
            for (unsigned c = 0; c < m_channels; ++c)
                interleaved[i * m_channels + c] = sample;
        }
        at += frames;
        return frames;
    }

    bool ok() const override { return true; }

private:
    unsigned m_channels;
    std::function<double()> m_now;
    double m_opened;
};

class VirtualDevices final : public CaptureDevices {
public:
    explicit VirtualDevices(std::function<double()> now_ms)
        : m_now(std::move(now_ms))
    {
        auto const microphone = [this](std::string id, std::string label, std::string group, unsigned channels, bool preferred) {
            CaptureDevice device;
            device.kind = CaptureDevice::Kind::Microphone;
            device.id = std::move(id);
            device.label = std::move(label);
            device.group = std::move(group);
            device.channels = channels;
            device.voice = true;
            device.echo = true;
            device.preferred = preferred;
            m_devices.push_back(std::move(device));
        };
        auto const pictures = [this](CaptureDevice::Kind kind, std::string id, std::string label, std::string group, std::string facing,
                                  std::vector<CameraMode> modes, bool preferred) {
            CaptureDevice device;
            device.kind = kind;
            device.id = std::move(id);
            device.label = std::move(label);
            device.group = std::move(group);
            device.facing = std::move(facing);
            device.modes = std::move(modes);
            device.preferred = preferred;
            m_devices.push_back(std::move(device));
        };
        std::vector<CameraMode> const modes { { 640, 480, 30 }, { 320, 240, 30 }, { 1280, 720, 30 }, { 1920, 1080, 30 } };
        microphone("virtual-microphone-1", "Virtual microphone 1", "virtual-1", 2, true);
        microphone("virtual-microphone-2", "Virtual microphone 2", "virtual-2", 1, false);
        pictures(CaptureDevice::Kind::Camera, "virtual-camera-1", "Virtual camera 1", "virtual-1", "user", modes, true);
        pictures(CaptureDevice::Kind::Camera, "virtual-camera-2", "Virtual camera 2", "virtual-2", "environment", modes, false);
        pictures(CaptureDevice::Kind::Display, "virtual-display", "Virtual screen", "", "", { { 1280, 720, 30 } }, true);
        m_devices.back().sound = "virtual-display-sound";
        m_devices.back().channels = 2;
    }

    void list(std::function<void(std::vector<CaptureDevice>)> done) override { done(m_devices); }

    void open_camera(std::string const& id, CameraMode const& mode, std::function<void(std::shared_ptr<Camera>, std::string)> done) override
    {
        for (CaptureDevice const& device : m_devices) {
            if (device.id != id || device.kind == CaptureDevice::Kind::Microphone)
                continue;
            Color const ground = device.preferred ? Color::rgb(0x20, 0x80, 0x40) : Color::rgb(0x80, 0x40, 0x20);
            done(std::make_shared<VirtualCamera>(mode, ground, m_now), {});
            return;
        }
        done(nullptr, "there is no such camera");
    }

    void open_microphone(std::string const& id, std::function<void(std::shared_ptr<Microphone>, std::string)> done) override
    {
        for (CaptureDevice const& device : m_devices) {
            if ((device.id == id && device.kind == CaptureDevice::Kind::Microphone) || (!id.empty() && device.sound == id)) {
                done(std::make_shared<VirtualMicrophone>(device.channels, m_now), {});
                return;
            }
        }
        done(nullptr, "there is no such microphone");
    }

private:
    std::function<double()> m_now;
    std::vector<CaptureDevice> m_devices;
};

}

std::shared_ptr<CaptureDevices> virtual_capture_devices(std::function<double()> now_ms)
{
    return std::make_shared<VirtualDevices>(std::move(now_ms));
}

}
