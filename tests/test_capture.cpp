#include "Test.h"

#include "core/Jpeg.h"
#include "platform/Capture.h"
#include "media/VoiceMicrophone.h"
#include "platform/PulseProtocol.h"
#include "ui/CaptureHub.h"
#include "ui/SiteRules.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef __linux__
#    include "platform/linux/CaptureLinux.h"

#    include <algorithm>
#    include <atomic>
#    include <cerrno>
#    include <mutex>

#    include <linux/videodev2.h>
#endif

// The capture seam: the devices that are not there, a camera's motion JPEG,
// and — on Linux — a camera of the kernel's as the seam speaks to one, with
// this test answering in the kernel's place. No device of the machine's is
// opened.

using namespace sashfold;

namespace {

void test_virtual_devices()
{
    double now = 0;
    std::shared_ptr<platform::CaptureDevices> const devices = platform::virtual_capture_devices([&now] { return now; });
    std::vector<platform::CaptureDevice> found;
    devices->list([&](std::vector<platform::CaptureDevice> list) { found = std::move(list); });
    auto const first = [&found](platform::CaptureDevice::Kind kind) -> platform::CaptureDevice const* {
        for (platform::CaptureDevice const& device : found) {
            if (device.kind == kind)
                return &device;
        }
        return nullptr;
    };
    platform::CaptureDevice const* const camera_device = first(platform::CaptureDevice::Kind::Camera);
    platform::CaptureDevice const* const microphone_device = first(platform::CaptureDevice::Kind::Microphone);
    CHECK(camera_device && microphone_device);
    if (!camera_device || !microphone_device)
        return;

    std::shared_ptr<platform::Camera> camera;
    devices->open_camera(camera_device->id, { 320, 240, 30 }, [&](std::shared_ptr<platform::Camera> opened, std::string) { camera = std::move(opened); });
    CHECK(camera != nullptr);
    if (camera) {
        now = 100;
        platform::Camera::Frame const one = camera->latest();
        CHECK(one.picture && one.picture->width() == 320 && one.picture->height() == 240);
        CHECK_EQ(camera->latest().serial, one.serial);
        now = 200;
        CHECK(camera->latest().serial > one.serial);
    }

    std::shared_ptr<platform::Microphone> microphone;
    devices->open_microphone(microphone_device->id, [&](std::shared_ptr<platform::Microphone> opened, std::string) { microphone = std::move(opened); });
    CHECK(microphone != nullptr);
    if (microphone) {
        std::uint64_t at = microphone->recorded();
        now += 100;
        std::vector<float> heard(std::size_t { microphone->rate() } * microphone->channels());
        CHECK_EQ(microphone->read(at, heard), std::size_t { microphone->rate() / 10 });
        CHECK_EQ(microphone->read(at, heard), std::size_t { 0 });
    }

    std::shared_ptr<platform::Camera> none;
    std::string why;
    devices->open_camera("no such camera", { 320, 240, 30 }, [&](std::shared_ptr<platform::Camera> opened, std::string error) {
        none = std::move(opened);
        why = std::move(error);
    });
    CHECK(none == nullptr && !why.empty());
}

// The one camera there is, which runs one way at a time as a real one does.
int cameras_running = 0; // touched on the hub's thread, read when that rests
int cameras_started = 0;

class OneCamera final : public platform::Camera {
public:
    explicit OneCamera(platform::CameraMode const& mode)
        : m_mode(mode)
    {
        ++cameras_running;
        ++cameras_started;
        m_frame = { std::make_shared<Bitmap>(mode.width, mode.height), 1 };
    }
    ~OneCamera() override { --cameras_running; }
    Frame latest() override { return m_frame; }
    platform::CameraMode mode() const override { return m_mode; }
    bool ok() const override { return true; }

private:
    platform::CameraMode m_mode;
    Frame m_frame;
};

void test_hub()
{
    ui::CaptureSource source;
    source.list = [] {
        platform::CaptureDevice camera;
        camera.kind = platform::CaptureDevice::Kind::Camera;
        camera.id = "one";
        camera.modes = { { 320, 240, 30 }, { 640, 480, 30 }, { 1280, 720, 30 }, { 1280, 720, 60 } };
        return std::vector { camera };
    };
    source.open_camera = [](std::string const& id, platform::CameraMode const& mode, std::string& error) -> std::shared_ptr<platform::Camera> {
        if (cameras_running != 0 || id != "one" || mode.width > 1280) {
            error = "busy";
            return nullptr;
        }
        return std::make_shared<OneCamera>(mode);
    };
    source.open_microphone = [](std::string const&, std::string& error) -> std::shared_ptr<platform::Microphone> {
        error = "none";
        return nullptr;
    };
    std::shared_ptr<platform::CaptureDevices> hub = ui::make_capture_hub(source);
    auto const open = [&hub](platform::CameraMode const& mode) {
        std::promise<std::shared_ptr<platform::Camera>> answer;
        hub->open_camera("one", mode, [&answer](std::shared_ptr<platform::Camera> camera, std::string) { answer.set_value(std::move(camera)); });
        return answer.get_future().get();
    };
    // (What was asked of the hub before this has been done when it answers.)
    auto const rest = [&hub] {
        std::promise<void> answer;
        hub->list([&answer](std::vector<platform::CaptureDevice>) { answer.set_value(); });
        answer.get_future().get();
    };

    std::shared_ptr<platform::Camera> first = open({ 640, 480, 30 });
    CHECK(first && first->latest().picture && first->latest().picture->width() == 640);
    std::uint64_t const serial = first->latest().serial;
    // One that wants less looks through the same camera.
    std::shared_ptr<platform::Camera> second = open({ 320, 240, 30 });
    CHECK(second && second->mode().width == 640);
    CHECK_EQ(cameras_started, 1);
    // One that wants more has it run larger, for both, and the pictures go on.
    std::shared_ptr<platform::Camera> third = open({ 1280, 720, 30 });
    CHECK(third && third->mode().width == 1280 && first->mode().width == 1280);
    CHECK_EQ(cameras_started, 2);
    CHECK_EQ(cameras_running, 1);
    CHECK(first->latest().picture->width() == 1280 && first->latest().serial > serial);
    // What it cannot do leaves it as it was.
    CHECK(open({ 1920, 1080, 30 }) == nullptr);
    CHECK(first->ok() && first->mode().width == 1280);
    CHECK_EQ(cameras_running, 1);
    // Let go by all but one, it runs; by the last, it stops.
    first.reset();
    second.reset();
    rest();
    CHECK_EQ(cameras_running, 1);
    third.reset();
    rest();
    CHECK_EQ(cameras_running, 0);
    // Held longer than the hub itself.
    first = open({ 320, 240, 30 });
    CHECK(first != nullptr);
    hub.reset();
    CHECK(first && first->latest().picture);
    first.reset();
    CHECK_EQ(cameras_running, 0);
}

void test_names_of_devices()
{
    ui::SiteRules rules;
    std::string const one = rules.capture_secret("https://one.test", 100);
    std::string const two = rules.capture_secret("https://two.test", 200);
    CHECK(one.size() == 64 && two.size() == 64 && one != two);
    CHECK_EQ(rules.capture_secret("https://one.test", 300), one);
    ui::SiteRules later;
    CHECK(later.restore_capture_secrets(rules.capture_secrets_json()));
    CHECK_EQ(later.capture_secret("https://two.test", 300), two);
    CHECK_EQ(later.forget_capture_secrets(150), std::size_t { 1 });
    CHECK_EQ(later.capture_secret("https://one.test", 300), one);
    CHECK(later.capture_secret("https://two.test", 300) != two);
    CHECK_EQ(later.forget_capture_secrets(0, "https://one.test"), std::size_t { 1 });
    CHECK(later.capture_secret("https://one.test", 300) != one);
    CHECK(!later.restore_capture_secrets("[]"));
}

// Sound that is recorded as the test says.
class ToldMicrophone final : public platform::Microphone {
public:
    unsigned rate() const override { return 48000; }
    unsigned channels() const override { return 1; }
    std::uint64_t recorded() const override { return samples.size(); }
    std::size_t read(std::uint64_t& at, std::span<float> out) override
    {
        std::size_t const count = std::min<std::size_t>(out.size(), samples.size() - static_cast<std::size_t>(at));
        std::copy_n(samples.begin() + static_cast<std::ptrdiff_t>(at), count, out.begin());
        at += count;
        return count;
    }
    bool ok() const override { return true; }
    std::shared_ptr<platform::Microphone> played() const override { return beside; }

    std::vector<float> samples;
    std::shared_ptr<ToldMicrophone> beside;
};

// Something like speech: a buzz that comes and goes, at a pitch that moves.
std::vector<float> speech(std::size_t length, std::uint32_t seed, float pitch)
{
    auto const random = [&seed] {
        seed = seed * 1664525 + 1013904223;
        return static_cast<float>(seed >> 8) / 8388608.0F - 1;
    };
    std::vector<float> out(length);
    float phase = 0;
    float low = 0;
    float lower = 0;
    float loud = 0;
    float goal = 1;
    float now = pitch;
    for (std::size_t i = 0; i < length; ++i) {
        if (i % 9600 == 0) {
            goal = random() > -0.3F ? 1.0F : 0.0F;
            now = pitch * (1 + 0.3F * random());
        }
        loud += (goal - loud) * 0.001F;
        phase += now / 48000;
        phase -= phase > 1 ? 1.0F : 0.0F;
        low += 0.25F * ((phase < 0.1F ? 1.0F : -0.11F) + 0.15F * random() - low);
        lower += 0.35F * (low - lower);
        out[i] = 0.5F * loud * lower;
    }
    return out;
}

double power(std::vector<float> const& samples, double from, double to)
{
    double sum = 0;
    for (std::size_t i = static_cast<std::size_t>(from * 48000); i < static_cast<std::size_t>(to * 48000) && i < samples.size(); ++i)
        sum += static_cast<double>(samples[i]) * static_cast<double>(samples[i]);
    return sum / ((to - from) * 48000);
}

// How alike two sounds are, the second later by `late`: 1 for the same.
double likeness(std::vector<float> const& one, std::vector<float> const& two, std::size_t late, double from, double to)
{
    double both = 0;
    double first = 0;
    double second = 0;
    for (std::size_t i = static_cast<std::size_t>(from * 48000); i < static_cast<std::size_t>(to * 48000) && i + late < two.size(); ++i) {
        double const a = static_cast<double>(one[i]);
        double const b = static_cast<double>(two[i + late]);
        both += a * b;
        first += a * a;
        second += b * b;
    }
    return both / std::sqrt(first * second + 1e-20);
}

void test_voice()
{
    constexpr std::size_t second = 48000;
    constexpr std::size_t length = second * 14;
    constexpr std::size_t late = media::VoiceProcessor::delay;
    std::vector<float> const far = speech(length, 1, 120);
    std::vector<float> near = speech(length, 7, 210);
    std::fill_n(near.begin(), second * 8, 0.0F); // only the loudspeaker, for eight seconds
    // It rests from 5 s to 6 s, and is not recorded while it does.
    auto const rests = [](std::size_t i) { return i >= second * 5 && i < second * 6; };
    std::vector<float> heard = near;
    for (std::size_t i = 0; i < length; ++i) {
        for (auto const& [after, share] : { std::pair<std::size_t, float> { 900, 0.4F }, { 1500, 0.15F }, { 2700, -0.1F }, { 4100, 0.05F } }) {
            if (i >= after && !rests(i - after))
                heard[i] += share * far[i - after];
        }
    }

    auto const through = [&](media::VoiceOptions options, std::vector<float> const& sound, bool with_played) {
        auto microphone = std::make_shared<ToldMicrophone>();
        if (with_played)
            microphone->beside = std::make_shared<ToldMicrophone>();
        media::VoiceMicrophone voice(microphone, options);
        std::vector<float> out;
        std::vector<float> some(4800);
        std::uint64_t at = 0;
        // In pieces of ten milliseconds, what is played coming in up to two
        // pieces after what is heard.
        std::size_t given = 0;
        for (std::size_t to = 480; to <= sound.size(); to += 480) {
            microphone->samples.insert(microphone->samples.end(), sound.begin() + static_cast<std::ptrdiff_t>(to - 480), sound.begin() + static_cast<std::ptrdiff_t>(to));
            std::size_t const wait = 480 * (to / 480 % 3);
            for (; with_played && given + wait < to; ++given) {
                if (!rests(given))
                    microphone->beside->samples.push_back(far[given]);
            }
            while (std::size_t const got = voice.read(at, some))
                out.insert(out.end(), some.begin(), some.begin() + static_cast<std::ptrdiff_t>(got));
        }
        return out;
    };

    // The echo goes, and stays gone after a rest; a voice over it is left.
    std::vector<float> out = through({ .echo = true }, heard, true);
    CHECK(out.size() > length - 4 * media::VoiceProcessor::block);
    std::fprintf(stderr, "  echo left: %.4f at 3 s, %.4f at 7 s; the voice over it %.3f alike, %.3f before\n", power(out, 3, 5) / power(heard, 3, 5),
        power(out, 7, 8) / power(heard, 7, 8), likeness(near, out, late, 9, 13), likeness(near, heard, 0, 9, 13));
    CHECK(power(out, 3, 5) < power(heard, 3, 5) * 0.05);
    CHECK(power(out, 7, 8) < power(heard, 7, 8) * 0.05);
    CHECK(likeness(near, out, late, 9, 13) > 0.97);
    // With nothing known of what is played, nothing is taken away.
    CHECK(likeness(near, through({ .echo = true }, near, false), late, 9, 13) > 0.99);

    // Steady noise comes down, and the voice over it does not.
    std::vector<float> noisy = near;
    std::uint32_t seed = 5;
    for (float& sample : noisy) {
        seed = seed * 1664525 + 1013904223;
        sample += 0.02F * (static_cast<float>(seed >> 8) / 8388608.0F - 1);
    }
    out = through({ .noise = true }, noisy, false);
    CHECK(power(out, 4, 7) < power(noisy, 4, 7) * 0.15);
    CHECK(likeness(near, out, late, 9, 13) > 0.98);

    // One who speaks softly is brought up, one who shouts is not cut off.
    std::vector<float> soft = near;
    for (float& sample : soft)
        sample *= 0.1F;
    CHECK(power(through({ .gain = true }, soft, false), 12, 13.5) > power(soft, 12, 13.5) * 9);
    for (float& sample : soft)
        sample *= 90;
    out = through({ .gain = true }, soft, false);
    CHECK(std::all_of(out.begin(), out.end(), [](float sample) { return std::fabs(sample) <= 1; }));
    CHECK(power(out, 12, 13.5) < power(soft, 12, 13.5));

    // Asked for nothing, it changes nothing.
    out = through({}, near, false);
    CHECK(std::equal(out.begin(), out.end(), near.begin()));
}

Bitmap test_card(int width, int height)
{
    Bitmap picture(width, height);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            std::size_t const at = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) + static_cast<std::size_t>(x)) * 4;
            picture.writable_pixels()[at] = static_cast<std::uint8_t>(x * 255 / width);
            picture.writable_pixels()[at + 1] = static_cast<std::uint8_t>(y * 255 / height);
            picture.writable_pixels()[at + 2] = 90;
            picture.writable_pixels()[at + 3] = 255;
        }
    }
    return picture;
}

// The frame of a motion JPEG: a file without its Huffman tables.
std::vector<std::uint8_t> without_tables(std::vector<std::uint8_t> const& file)
{
    std::vector<std::uint8_t> out(file.begin(), file.begin() + 2);
    std::size_t at = 2;
    while (at + 4 <= file.size() && file[at + 1] != 0xDA) {
        std::size_t const length = 2 + (static_cast<std::size_t>(file[at + 2]) << 8 | file[at + 3]);
        if (file[at + 1] != 0xC4)
            out.insert(out.end(), file.begin() + static_cast<std::ptrdiff_t>(at), file.begin() + static_cast<std::ptrdiff_t>(at + length));
        at += length;
    }
    out.insert(out.end(), file.begin() + static_cast<std::ptrdiff_t>(at), file.end());
    return out;
}

void test_motion_jpeg()
{
    std::vector<std::uint8_t> const file = encode_jpeg(test_card(64, 48), 90);
    std::vector<std::uint8_t> const frame = without_tables(file);
    CHECK(frame.size() + 300 < file.size());
    std::optional<Bitmap> const whole = decode_jpeg(file);
    std::optional<Bitmap> const bare = decode_jpeg(frame);
    CHECK(whole && bare);
    if (whole && bare)
        CHECK(whole->pixels() == bare->pixels());
}

void test_property_lists()
{
    using namespace platform::pulse;
    std::vector<std::pair<std::string, std::string>> const said { { "device.class", "sound" }, { "empty", "" }, { "sysfs.path", "/devices/x" } };
    Writer writer(Command::Reply, 1);
    writer.sample_spec(SampleFormat::S16Le, 2, 44100).proplist(said).u32(7);
    Reader reader(writer.payload());
    reader.u32();
    reader.u32();
    std::optional<Reader::SampleSpec> const spec = reader.sample_spec();
    CHECK(spec && spec->channels == 2 && spec->rate == 44100);
    CHECK(reader.proplist() == said);
    CHECK_EQ(reader.u32().value_or(0), 7u);
    CHECK_EQ(reader.remaining(), std::size_t { 0 });
    // An encoding the server offers, passed over whole.
    std::vector<std::uint8_t> const offered { 'f', 'B', 1, 'P', 'N', 'L', 0, 0, 0, 9 };
    Reader passing(offered);
    CHECK(passing.skip());
    CHECK_EQ(passing.u32().value_or(0), 9u);
    // Cut short anywhere, it ends without reading past what there is.
    for (std::size_t length = 0; length < writer.payload().size(); ++length) {
        Reader cut(writer.payload().first(length));
        cut.u32();
        cut.u32();
        cut.sample_spec();
        cut.proplist();
        cut.u32();
        CHECK(!cut.ok());
    }
}

#ifdef __linux__

// A camera with two formats: YUYV to 640x480, and motion JPEG to 1280x720.
struct FakeCamera {
    std::mutex lock;
    v4l2_pix_format format {};
    std::vector<std::vector<std::uint8_t>> buffers;
    std::vector<std::uint32_t> queued;
    bool streaming = false;
    bool gone = false;
    bool busy = false;
    int open = 0;
    int mapped = 0;
};
FakeCamera fake;

int answer(unsigned long request, void* argument)
{
    std::lock_guard<std::mutex> const guard(fake.lock);
    auto const fail = [](int why) {
        errno = why;
        return -1;
    };
    if (fake.gone)
        return fail(ENODEV);
    switch (request) {
    case VIDIOC_ENUM_FMT: {
        auto& description = *static_cast<v4l2_fmtdesc*>(argument);
        if (description.index > 1)
            return fail(EINVAL);
        description.pixelformat = description.index == 0 ? V4L2_PIX_FMT_MJPEG : V4L2_PIX_FMT_YUYV;
        return 0;
    }
    case VIDIOC_ENUM_FRAMESIZES: {
        auto& size = *static_cast<v4l2_frmsizeenum*>(argument);
        bool const jpeg = size.pixel_format == V4L2_PIX_FMT_MJPEG;
        if (size.index > (jpeg ? 1u : 0u))
            return fail(EINVAL);
        size.type = V4L2_FRMSIZE_TYPE_DISCRETE;
        size.discrete = size.index == 0 ? v4l2_frmsize_discrete { 640, 480 } : v4l2_frmsize_discrete { 1280, 720 };
        return 0;
    }
    case VIDIOC_ENUM_FRAMEINTERVALS: {
        auto& interval = *static_cast<v4l2_frmivalenum*>(argument);
        if (interval.index > 0)
            return fail(EINVAL);
        interval.type = V4L2_FRMIVAL_TYPE_DISCRETE;
        interval.discrete = { 1, interval.pixel_format == V4L2_PIX_FMT_MJPEG ? 60u : 30u };
        return 0;
    }
    case VIDIOC_S_FMT: {
        if (fake.busy)
            return fail(EBUSY);
        auto& pix = static_cast<v4l2_format*>(argument)->fmt.pix;
        pix.bytesperline = pix.pixelformat == V4L2_PIX_FMT_YUYV ? pix.width * 2 + 16 : 0; // rows with room at their ends
        pix.sizeimage = pix.pixelformat == V4L2_PIX_FMT_YUYV ? pix.bytesperline * pix.height : pix.width * pix.height;
        fake.format = pix;
        return 0;
    }
    case VIDIOC_S_PARM:
        return 0;
    case VIDIOC_REQBUFS:
        static_cast<v4l2_requestbuffers*>(argument)->count = 2;
        fake.buffers.assign(2, std::vector<std::uint8_t>(fake.format.sizeimage));
        return 0;
    case VIDIOC_QUERYBUF: {
        auto& buffer = *static_cast<v4l2_buffer*>(argument);
        buffer.length = fake.format.sizeimage;
        buffer.m.offset = buffer.index;
        return 0;
    }
    case VIDIOC_QBUF:
        fake.queued.push_back(static_cast<v4l2_buffer*>(argument)->index);
        return 0;
    case VIDIOC_DQBUF: {
        if (fake.queued.empty())
            return fail(EAGAIN);
        auto& buffer = *static_cast<v4l2_buffer*>(argument);
        buffer.index = fake.queued.front();
        fake.queued.erase(fake.queued.begin());
        std::vector<std::uint8_t>& bytes = fake.buffers[buffer.index];
        if (fake.format.pixelformat == V4L2_PIX_FMT_MJPEG) {
            std::vector<std::uint8_t> const frame
                = without_tables(encode_jpeg(test_card(static_cast<int>(fake.format.width), static_cast<int>(fake.format.height)), 80));
            std::copy(frame.begin(), frame.end(), bytes.begin());
            buffer.bytesused = static_cast<std::uint32_t>(frame.size());
        } else {
            // Pure red in BT.601: Y 81, Cb 90, Cr 240.
            for (std::size_t i = 0; i + 3 < bytes.size(); i += 4) {
                bytes[i] = 81;
                bytes[i + 1] = 90;
                bytes[i + 2] = 81;
                bytes[i + 3] = 240;
            }
            buffer.bytesused = static_cast<std::uint32_t>(bytes.size());
        }
        return 0;
    }
    case VIDIOC_STREAMON:
        fake.streaming = true;
        return 0;
    case VIDIOC_STREAMOFF:
        fake.streaming = false;
        fake.queued.clear();
        return 0;
    default:
        return fail(EINVAL);
    }
}

constexpr platform::V4l2Calls fake_calls {
    [](char const*, int) {
        ++fake.open;
        return 1000;
    },
    [](int) {
        --fake.open;
        return 0;
    },
    [](int, unsigned long request, void* argument) { return answer(request, argument); },
    [](std::size_t, int, long long offset) -> void* {
        ++fake.mapped;
        return fake.buffers[static_cast<std::size_t>(offset)].data();
    },
    [](void*, std::size_t) {
        --fake.mapped;
        return 0;
    },
    [](int, int, int) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return 1;
    },
};

platform::Camera::Frame first_frame(platform::Camera& camera)
{
    for (int i = 0; i < 5000 && !camera.latest().picture; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return camera.latest();
}

void test_kernel_camera()
{
    std::vector<platform::CameraMode> const modes = platform::v4l2_modes(fake_calls, 1000);
    CHECK((modes == std::vector<platform::CameraMode> { { 640, 480, 60 }, { 1280, 720, 60 } }));

    std::string error;
    {
        // What needs no decoding, where it is fast enough.
        std::shared_ptr<platform::Camera> const camera = platform::open_v4l2_camera(fake_calls, "/dev/none", { 640, 480, 30 }, error);
        CHECK(camera != nullptr);
        if (!camera)
            return;
        platform::Camera::Frame const frame = first_frame(*camera);
        CHECK(frame.picture && frame.picture->width() == 640 && frame.picture->height() == 480);
        CHECK_EQ(fake.format.pixelformat, V4L2_PIX_FMT_YUYV);
        if (frame.picture) {
            std::vector<std::uint8_t> const& pixels = frame.picture->pixels();
            for (std::size_t const at : { std::size_t { 0 }, pixels.size() - 4 }) {
                CHECK(pixels[at] > 245 && pixels[at + 1] < 10 && pixels[at + 2] < 10 && pixels[at + 3] == 255);
            }
        }
        CHECK(camera->ok());
        // Pulled out: it says so, and is let go like any other.
        {
            std::lock_guard<std::mutex> const guard(fake.lock);
            fake.gone = true;
        }
        for (int i = 0; i < 5000 && camera->ok(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(!camera->ok());
        std::lock_guard<std::mutex> const guard(fake.lock);
        fake.gone = false;
    }
    CHECK(!fake.streaming && fake.open == 0 && fake.mapped == 0);
    for (platform::CameraMode const mode : { platform::CameraMode { 640, 480, 60 }, platform::CameraMode { 1280, 720, 30 } }) {
        std::shared_ptr<platform::Camera> const camera = platform::open_v4l2_camera(fake_calls, "/dev/none", mode, error);
        CHECK(camera && first_frame(*camera).picture);
        CHECK_EQ(fake.format.pixelformat, V4L2_PIX_FMT_MJPEG);
        CHECK(camera && camera->mode().width == mode.width);
    }
    fake.busy = true;
    CHECK(platform::open_v4l2_camera(fake_calls, "/dev/none", { 640, 480, 30 }, error) == nullptr);
    CHECK_EQ(error, "another program is using the camera");
    CHECK(fake.open == 0 && fake.mapped == 0);
}

void test_hardware()
{
    // A camera and its microphone are one USB device; its hub is not.
    CHECK_EQ(platform::hardware_of("/sys/devices/pci0000:00/0000:00:08.1/usb6/6-1/6-1.4/6-1.4:1.0"), "/sys/devices/pci0000:00/0000:00:08.1/usb6/6-1/6-1.4");
    CHECK_EQ(platform::hardware_of("/sys/devices/pci0000:00/0000:00:08.1/usb6/6-1/6-1.4/6-1.4:1.2/sound/card3"),
        "/sys/devices/pci0000:00/0000:00:08.1/usb6/6-1/6-1.4");
    CHECK_EQ(platform::hardware_of("/sys/devices/pci0000:00/0000:00:1f.3/sound/card0"), "/sys/devices/pci0000:00/0000:00:1f.3/sound/card0");
}

#endif

}

int main()
{
    test_virtual_devices();
    test_hub();
    test_voice();
    test_names_of_devices();
    test_motion_jpeg();
    test_property_lists();
#ifdef __linux__
    test_kernel_camera();
    test_hardware();
#endif
    return sashfold::test::report("capture");
}
