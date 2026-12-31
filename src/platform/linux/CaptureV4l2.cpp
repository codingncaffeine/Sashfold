#include "platform/linux/CaptureLinux.h"

#include "core/Jpeg.h"
#include "media/Yuv.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

// Cameras on Linux: the kernel's own video interface, with no library
// between. A camera names the formats, the sizes and the rates it has; the
// format is chosen here for the size and the rate asked for. It fills
// buffers of the kernel's in turn, which are read where they lie. Opening a
// camera to ask what it can do does not start it; its light comes on when
// the stream does.
//
// A system library in some distributions looks after cameras that give
// nothing but raw sensor data. Those are not listed: they have no format
// below.

namespace sashfold::platform {

namespace {

constexpr unsigned buffers_wanted = 4;

// The formats read here, the ones with the least work in them first. Motion
// JPEG is how a camera sends large pictures over a wire that is too narrow.
constexpr std::uint32_t formats[] = { V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_YUV420, V4L2_PIX_FMT_YVU420, V4L2_PIX_FMT_YUYV, V4L2_PIX_FMT_UYVY,
    V4L2_PIX_FMT_MJPEG, V4L2_PIX_FMT_JPEG };

// Tried on a camera that gives a range of sizes rather than a list.
constexpr std::pair<unsigned, unsigned> usual_sizes[] = { { 320, 240 }, { 640, 360 }, { 640, 480 }, { 800, 600 }, { 1280, 720 }, { 1920, 1080 }, { 3840, 2160 } };

int control(V4l2Calls const& calls, int fd, unsigned long request, void* argument)
{
    int result = 0;
    do {
        result = calls.control(fd, request, argument);
    } while (result < 0 && errno == EINTR);
    return result;
}

double rate_of(v4l2_fract const& interval)
{
    return interval.numerator == 0 ? 0 : static_cast<double>(interval.denominator) / interval.numerator;
}

// The rates a format has at a size; one unsaid is taken for 30.
std::vector<double> rates_at(V4l2Calls const& calls, int fd, std::uint32_t format, unsigned width, unsigned height)
{
    std::vector<double> rates;
    v4l2_frmivalenum interval {};
    interval.pixel_format = format;
    interval.width = width;
    interval.height = height;
    for (; interval.index < 64 && control(calls, fd, VIDIOC_ENUM_FRAMEINTERVALS, &interval) == 0; ++interval.index) {
        if (interval.type != V4L2_FRMIVAL_TYPE_DISCRETE) {
            rates.push_back(rate_of(interval.stepwise.min)); // the shortest interval
            break;
        }
        rates.push_back(rate_of(interval.discrete));
    }
    std::erase_if(rates, [](double rate) { return !(rate > 0); });
    if (rates.empty())
        rates.push_back(30);
    return rates;
}

std::vector<std::pair<unsigned, unsigned>> sizes_of(V4l2Calls const& calls, int fd, std::uint32_t format)
{
    std::vector<std::pair<unsigned, unsigned>> sizes;
    v4l2_frmsizeenum size {};
    size.pixel_format = format;
    for (; size.index < 256 && control(calls, fd, VIDIOC_ENUM_FRAMESIZES, &size) == 0; ++size.index) {
        if (size.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
            sizes.emplace_back(size.discrete.width, size.discrete.height);
            continue;
        }
        v4l2_frmsize_stepwise const& range = size.stepwise;
        for (auto const& [width, height] : usual_sizes) {
            if (width >= range.min_width && width <= range.max_width && height >= range.min_height && height <= range.max_height
                && (range.step_width == 0 || (width - range.min_width) % range.step_width == 0)
                && (range.step_height == 0 || (height - range.min_height) % range.step_height == 0))
                sizes.emplace_back(width, height);
        }
        break;
    }
    return sizes;
}

std::vector<std::uint32_t> formats_of(V4l2Calls const& calls, int fd)
{
    std::vector<std::uint32_t> has;
    v4l2_fmtdesc description {};
    description.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    for (; description.index < 64 && control(calls, fd, VIDIOC_ENUM_FMT, &description) == 0; ++description.index)
        has.push_back(description.pixelformat);
    std::vector<std::uint32_t> read;
    for (std::uint32_t const format : formats) {
        if (std::find(has.begin(), has.end(), format) != has.end())
            read.push_back(format);
    }
    return read;
}

// A camera's buffer as a picture; null for one that is short or broken.
std::shared_ptr<Bitmap const> picture_of(v4l2_pix_format const& format, media::YuvColour color, std::span<std::uint8_t const> bytes, media::Nv12Picture& planes)
{
    int const width = static_cast<int>(format.width);
    int const height = static_cast<int>(format.height);
    if (format.pixelformat == V4L2_PIX_FMT_MJPEG || format.pixelformat == V4L2_PIX_FMT_JPEG) {
        std::optional<Bitmap> picture = decode_jpeg(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
        if (!picture || picture->width() != width || picture->height() != height)
            return nullptr;
        return std::make_shared<Bitmap const>(std::move(*picture));
    }
    bool const packed = format.pixelformat == V4L2_PIX_FMT_YUYV || format.pixelformat == V4L2_PIX_FMT_UYVY;
    std::size_t const across = static_cast<std::size_t>(width);
    std::size_t const down = static_cast<std::size_t>(height);
    std::size_t const stride = std::max<std::size_t>(format.bytesperline, packed ? across * 2 : across);
    planes.width = width;
    planes.height = height;
    std::size_t const half_across = static_cast<std::size_t>(planes.chroma_width());
    std::size_t const half_down = static_cast<std::size_t>(planes.chroma_height());
    planes.luma.resize(across * down);
    planes.chroma.resize(half_across * 2 * half_down);
    if (packed) {
        if (across % 2 != 0 || bytes.size() < stride * (down - 1) + across * 2)
            return nullptr;
        std::size_t const luma_at = format.pixelformat == V4L2_PIX_FMT_YUYV ? 0 : 1;
        for (std::size_t y = 0; y < down; ++y) {
            std::uint8_t const* const row = bytes.data() + y * stride;
            for (std::size_t x = 0; x < across; ++x)
                planes.luma[y * across + x] = row[x * 2 + luma_at];
        }
        for (std::size_t y = 0; y < half_down; ++y) {
            // Color for every line, of which two share one here.
            std::uint8_t const* const upper = bytes.data() + y * 2 * stride + (1 - luma_at);
            std::uint8_t const* const lower = y * 2 + 1 < down ? upper + stride : upper;
            for (std::size_t x = 0; x < half_across * 2; ++x)
                planes.chroma[y * half_across * 2 + x] = static_cast<std::uint8_t>((upper[x * 2] + lower[x * 2] + 1) / 2);
        }
    } else {
        bool const interleaved = format.pixelformat == V4L2_PIX_FMT_NV12;
        std::size_t const chroma_stride = interleaved ? stride : stride / 2;
        std::size_t const first = stride * down;
        std::size_t const second = first + chroma_stride * half_down;
        std::size_t const last = (interleaved ? first : second) + chroma_stride * (half_down - 1) + (interleaved ? half_across * 2 : half_across);
        if (chroma_stride < (interleaved ? half_across * 2 : half_across) || bytes.size() < last)
            return nullptr;
        for (std::size_t y = 0; y < down; ++y)
            std::memcpy(&planes.luma[y * across], bytes.data() + y * stride, across);
        bool const blue_first = format.pixelformat == V4L2_PIX_FMT_YUV420;
        for (std::size_t y = 0; y < half_down; ++y) {
            std::uint8_t* const out = &planes.chroma[y * half_across * 2];
            if (interleaved) {
                std::memcpy(out, bytes.data() + first + y * chroma_stride, half_across * 2);
                continue;
            }
            std::uint8_t const* const blue = bytes.data() + (blue_first ? first : second) + y * chroma_stride;
            std::uint8_t const* const red = bytes.data() + (blue_first ? second : first) + y * chroma_stride;
            for (std::size_t x = 0; x < half_across; ++x) {
                out[x * 2] = blue[x];
                out[x * 2 + 1] = red[x];
            }
        }
    }
    auto picture = std::make_shared<Bitmap>(width, height);
    media::nv12_to_rgba(planes, color, picture->writable_pixels());
    return picture;
}

// How the camera says its samples are to be read; unsaid, the way a webcam's
// always were (BT.601, studio range).
media::YuvColour color_of(v4l2_pix_format const& format)
{
    media::YuvColour color;
    color.matrix = media::YuvMatrix::Bt601;
    if (format.ycbcr_enc == V4L2_YCBCR_ENC_709 || (format.ycbcr_enc == V4L2_YCBCR_ENC_DEFAULT && format.colorspace == V4L2_COLORSPACE_REC709))
        color.matrix = media::YuvMatrix::Bt709;
    color.full_range = format.quantization == V4L2_QUANTIZATION_FULL_RANGE;
    return color;
}

class V4l2Camera final : public Camera {
public:
    V4l2Camera(V4l2Calls const& calls, int fd)
        : m_calls(calls)
        , m_fd(fd)
        , m_wake(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK))
    {
    }

    ~V4l2Camera() override
    {
        m_stop.store(true);
        std::uint64_t const one = 1;
        [[maybe_unused]] ssize_t const written = ::write(m_wake, &one, sizeof one);
        if (m_thread.joinable())
            m_thread.join();
        if (m_streaming) {
            int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            control(m_calls, m_fd, VIDIOC_STREAMOFF, &type);
        }
        for (Mapped const& buffer : m_buffers)
            m_calls.unmap(buffer.address, buffer.length);
        m_calls.close(m_fd);
        if (m_wake >= 0)
            ::close(m_wake);
    }

    bool start(CameraMode const& wanted, std::string& error)
    {
        std::optional<std::uint32_t> const chosen = format_for(wanted);
        if (!chosen) {
            error = "the camera gives no pictures in a format that is read here";
            return false;
        }
        v4l2_format format {};
        format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        format.fmt.pix.width = static_cast<std::uint32_t>(wanted.width);
        format.fmt.pix.height = static_cast<std::uint32_t>(wanted.height);
        format.fmt.pix.pixelformat = *chosen;
        format.fmt.pix.field = V4L2_FIELD_ANY;
        if (control(m_calls, m_fd, VIDIOC_S_FMT, &format) != 0)
            return refused(error, "take the format");
        m_format = format.fmt.pix;
        if (m_format.pixelformat != *chosen || m_format.width == 0 || m_format.height == 0 || m_format.width > 16384 || m_format.height > 16384) {
            error = "the camera chose a format of its own";
            return false;
        }
        m_mode = { static_cast<int>(m_format.width), static_cast<int>(m_format.height), wanted.rate };
        v4l2_streamparm parameters {};
        parameters.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        parameters.parm.capture.timeperframe.numerator = 1000;
        parameters.parm.capture.timeperframe.denominator = static_cast<std::uint32_t>(std::lround(std::clamp(wanted.rate, 1.0, 1000.0) * 1000));
        // (A camera with one rate alone has nothing to be asked.)
        if (control(m_calls, m_fd, VIDIOC_S_PARM, &parameters) == 0) {
            if (double const rate = rate_of(parameters.parm.capture.timeperframe); rate > 0)
                m_mode.rate = rate;
        }

        v4l2_requestbuffers request {};
        request.count = buffers_wanted;
        request.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        request.memory = V4L2_MEMORY_MMAP;
        if (control(m_calls, m_fd, VIDIOC_REQBUFS, &request) != 0 || request.count == 0)
            return refused(error, "give buffers");
        for (std::uint32_t i = 0; i < request.count; ++i) {
            v4l2_buffer buffer = blank(i);
            if (control(m_calls, m_fd, VIDIOC_QUERYBUF, &buffer) != 0)
                return refused(error, "give a buffer");
            void* const address = m_calls.map(buffer.length, m_fd, buffer.m.offset);
            if (!address)
                return refused(error, "share a buffer");
            m_buffers.push_back({ address, buffer.length });
            if (control(m_calls, m_fd, VIDIOC_QBUF, &buffer) != 0)
                return refused(error, "take a buffer");
        }
        int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (control(m_calls, m_fd, VIDIOC_STREAMON, &type) != 0)
            return refused(error, "start");
        m_streaming = true;
        m_thread = std::thread([this] { run(); });
        return true;
    }

    Frame latest() override
    {
        std::lock_guard<std::mutex> const guard(m_lock);
        return m_frame;
    }
    CameraMode mode() const override { return m_mode; }
    bool ok() const override { return !m_failed.load(); }

private:
    struct Mapped {
        void* address = nullptr;
        std::size_t length = 0;
    };

    static v4l2_buffer blank(std::uint32_t index)
    {
        v4l2_buffer buffer {};
        buffer.index = index;
        buffer.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buffer.memory = V4L2_MEMORY_MMAP;
        return buffer;
    }

    static bool refused(std::string& error, char const* what)
    {
        error = errno == EBUSY ? std::string("another program is using the camera")
                               : "the camera would not " + std::string(what) + ": " + std::strerror(errno);
        return false;
    }

    // The first format that has the size at the rate; failing that, the one
    // that comes nearest to the rate at it.
    std::optional<std::uint32_t> format_for(CameraMode const& wanted) const
    {
        std::optional<std::uint32_t> best;
        double best_rate = 0;
        for (std::uint32_t const format : formats_of(m_calls, m_fd)) {
            std::vector<std::pair<unsigned, unsigned>> const sizes = sizes_of(m_calls, m_fd, format);
            std::pair const size { static_cast<unsigned>(wanted.width), static_cast<unsigned>(wanted.height) };
            if (!sizes.empty() && std::find(sizes.begin(), sizes.end(), size) == sizes.end())
                continue;
            std::vector<double> const rates = rates_at(m_calls, m_fd, format, size.first, size.second);
            double const most = *std::max_element(rates.begin(), rates.end());
            if (most + 0.5 >= wanted.rate)
                return format;
            if (!best || most > best_rate) {
                best = format;
                best_rate = most;
            }
        }
        return best;
    }

    void run()
    {
        media::YuvColour const color = color_of(m_format);
        media::Nv12Picture planes;
        while (!m_stop.load()) {
            int const ready = m_calls.wait(m_fd, m_wake, 1000);
            if (m_stop.load())
                break;
            if (ready == 0)
                continue;
            v4l2_buffer buffer = blank(0);
            if (ready < 0 || control(m_calls, m_fd, VIDIOC_DQBUF, &buffer) != 0) {
                if (ready > 0 && (errno == EAGAIN || errno == EIO))
                    continue; // nothing yet, or a picture that was lost on the way
                m_failed.store(true);
                break;
            }
            if (buffer.index < m_buffers.size() && (buffer.flags & V4L2_BUF_FLAG_ERROR) == 0) {
                Mapped const& mapped = m_buffers[buffer.index];
                std::size_t const used = std::min<std::size_t>(buffer.bytesused, mapped.length);
                if (std::shared_ptr<Bitmap const> picture = picture_of(m_format, color, { static_cast<std::uint8_t const*>(mapped.address), used }, planes)) {
                    std::lock_guard<std::mutex> const guard(m_lock);
                    m_frame.picture = std::move(picture);
                    ++m_frame.serial;
                }
            }
            if (control(m_calls, m_fd, VIDIOC_QBUF, &buffer) != 0) {
                m_failed.store(true);
                break;
            }
        }
    }

    V4l2Calls const& m_calls;
    int m_fd;
    int m_wake;
    bool m_streaming = false;
    v4l2_pix_format m_format {};
    CameraMode m_mode;
    std::vector<Mapped> m_buffers;

    mutable std::mutex m_lock;
    Frame m_frame;

    std::atomic<bool> m_failed { false };
    std::atomic<bool> m_stop { false };
    std::thread m_thread;
};

// A camera is opened for writing as well where that is allowed; reading is
// all it takes.
int open_node(V4l2Calls const& calls, std::string const& path)
{
    int const fd = calls.open(path.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK);
    return fd >= 0 ? fd : calls.open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
}

std::string first_line(std::filesystem::path const& path)
{
    std::ifstream file(path);
    std::string line;
    std::getline(file, line);
    return line;
}

struct Node {
    int number = 0;
    std::filesystem::path sysfs;
    std::string group; // the hardware it is part of
    // The name it keeps: the hardware's and its place in that. The node's
    // number is only the order it was plugged in.
    std::string id;
};

std::vector<Node> nodes_under(std::string const& sysfs_root)
{
    std::vector<Node> nodes;
    std::error_code error;
    for (std::filesystem::directory_iterator it(sysfs_root, error), last; !error && it != last; it.increment(error)) {
        std::string const name = it->path().filename().string();
        if (!name.starts_with("video") || name.size() <= 5 || name.find_first_not_of("0123456789", 5) != std::string::npos)
            continue;
        std::error_code unknown;
        std::filesystem::path const hardware = std::filesystem::canonical(it->path() / "device", unknown);
        Node node { std::atoi(name.c_str() + 5), it->path(), unknown ? name : hardware_of(hardware.string()), {} };
        node.id = node.group + "#" + first_line(node.sysfs / "index");
        nodes.push_back(std::move(node));
    }
    std::sort(nodes.begin(), nodes.end(), [](Node const& a, Node const& b) { return a.number < b.number; });
    return nodes;
}

}

V4l2Calls const& kernel_v4l2_calls()
{
    static constexpr V4l2Calls calls {
        [](char const* path, int flags) { return ::open(path, flags); },
        [](int fd) { return ::close(fd); },
        // (The request's type is one thing in one C library and another in the next.)
        [](int fd, unsigned long request, void* argument) { return ::ioctl(fd, static_cast<decltype(_IO(0, 0))>(request), argument); },
        [](std::size_t length, int fd, long long offset) -> void* {
            void* const address = ::mmap(nullptr, length, PROT_READ, MAP_SHARED, fd, static_cast<off_t>(offset));
            return address == MAP_FAILED ? nullptr : address;
        },
        [](void* address, std::size_t length) { return ::munmap(address, length); },
        [](int fd, int wake, int wait_ms) {
            pollfd fds[2] { { fd, POLLIN, 0 }, { wake, POLLIN, 0 } };
            int const ready = ::poll(fds, 2, wait_ms);
            if (ready < 0)
                return errno == EINTR ? 0 : -1;
            // (A camera that has gone says so when its buffer is asked for.)
            return fds[0].revents != 0 ? 1 : 0;
        },
    };
    return calls;
}

std::vector<CameraMode> v4l2_modes(V4l2Calls const& calls, int fd)
{
    std::vector<CameraMode> modes;
    for (std::uint32_t const format : formats_of(calls, fd)) {
        for (auto const& [width, height] : sizes_of(calls, fd, format)) {
            if (width == 0 || height == 0 || width > 16384 || height > 16384)
                continue;
            std::vector<double> const rates = rates_at(calls, fd, format, width, height);
            CameraMode const mode { static_cast<int>(width), static_cast<int>(height), *std::max_element(rates.begin(), rates.end()) };
            auto const same = std::find_if(modes.begin(), modes.end(), [&mode](CameraMode const& had) { return had.width == mode.width && had.height == mode.height; });
            if (same == modes.end())
                modes.push_back(mode);
            else
                same->rate = std::max(same->rate, mode.rate);
        }
    }
    return modes;
}

std::string hardware_of(std::string_view sysfs_path)
{
    // ".../usb6/6-1/6-1:1.0/...": the last part that is a USB device's name
    // (a bus, a dash and ports), before the interfaces, which have a colon.
    std::string_view rest = sysfs_path;
    std::size_t end = std::string_view::npos;
    for (std::size_t at = 0; at < rest.size();) {
        std::size_t const next = std::min(rest.find('/', at), rest.size());
        std::string_view const part = rest.substr(at, next - at);
        std::size_t const dash = part.find('-');
        if (dash != std::string_view::npos && dash > 0 && dash + 1 < part.size() && part.find_first_not_of("0123456789") == dash
            && part.substr(dash + 1).find_first_not_of("0123456789.") == std::string_view::npos)
            end = next;
        at = next + 1;
    }
    return std::string(end == std::string_view::npos ? sysfs_path : sysfs_path.substr(0, end));
}

std::vector<CaptureDevice> v4l2_cameras(std::string const& sysfs_root, std::string const& device_root)
{
    V4l2Calls const& calls = kernel_v4l2_calls();
    std::vector<CaptureDevice> found;
    for (Node const& node : nodes_under(sysfs_root)) {
        int const fd = open_node(calls, device_root + "/" + node.sysfs.filename().string());
        if (fd < 0)
            continue;
        v4l2_capability capability {};
        if (control(calls, fd, VIDIOC_QUERYCAP, &capability) == 0) {
            // A device of several nodes says what this one does apart from what all do.
            std::uint32_t const does = (capability.capabilities & V4L2_CAP_DEVICE_CAPS) != 0 ? capability.device_caps : capability.capabilities;
            CaptureDevice device;
            device.kind = CaptureDevice::Kind::Camera;
            if ((does & V4L2_CAP_VIDEO_CAPTURE) != 0 && (does & V4L2_CAP_STREAMING) != 0)
                device.modes = v4l2_modes(calls, fd);
            if (!device.modes.empty()) {
                device.id = node.id;
                device.group = node.group;
                device.label = first_line(node.sysfs / "name");
                // "Name: Name", as a driver that has one name for two things writes it.
                if (std::size_t const colon = device.label.find(": "); colon != std::string::npos && device.label.substr(colon + 2).starts_with(device.label.substr(0, colon)))
                    device.label.resize(colon);
                if (device.label.empty())
                    device.label = "Camera " + std::to_string(node.number);
                device.preferred = found.empty();
                found.push_back(std::move(device));
            }
        }
        calls.close(fd);
    }
    return found;
}

std::shared_ptr<Camera> open_v4l2_camera(V4l2Calls const& calls, std::string const& path, CameraMode const& mode, std::string& error)
{
    int const fd = open_node(calls, path);
    if (fd < 0) {
        error = "the camera could not be opened: " + std::string(std::strerror(errno));
        return nullptr;
    }
    auto camera = std::make_shared<V4l2Camera>(calls, fd);
    if (!camera->start(mode, error))
        return nullptr;
    return camera;
}

std::vector<CaptureDevice> list_capture_devices()
{
    std::vector<CaptureDevice> devices = pulse_microphones();
    for (CaptureDevice& camera : v4l2_cameras())
        devices.push_back(std::move(camera));
    return devices;
}

std::shared_ptr<Camera> open_system_camera(std::string const& id, CameraMode const& mode, std::string& error)
{
    for (Node const& node : nodes_under("/sys/class/video4linux")) {
        if (node.id == id)
            return open_v4l2_camera(kernel_v4l2_calls(), "/dev/" + node.sysfs.filename().string(), mode, error);
    }
    error = "the camera is not there any more";
    return nullptr;
}

}
