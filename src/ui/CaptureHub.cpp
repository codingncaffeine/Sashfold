#include "ui/CaptureHub.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace sashfold::ui {

namespace {

// The thread that waits on devices, and what it has to do.
class Work {
public:
    Work()
        : m_thread([this] { run(); })
    {
    }

    // What is still to be done is done, and nothing after it is taken.
    void end()
    {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            m_ended = true;
        }
        m_changed.notify_one();
        m_thread.join();
    }

    void add(std::function<void()> job)
    {
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            if (!m_ended) {
                m_jobs.push_back(std::move(job));
                job = nullptr;
            }
        }
        m_changed.notify_one();
        // (With the thread gone, the caller lets go of its device itself.)
    }

private:
    void run()
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        for (;;) {
            m_changed.wait(lock, [this] { return m_ended || !m_jobs.empty(); });
            if (m_jobs.empty())
                return;
            {
                std::function<void()> const job = std::move(m_jobs.front());
                m_jobs.pop_front();
                lock.unlock();
                job();
            }
            lock.lock();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_changed;
    std::deque<std::function<void()>> m_jobs;
    bool m_ended = false;
    std::thread m_thread; // the last: it uses the others
};

// A device whose last holder lets go of it on the hub's thread: a camera
// can take a tenth of a second to stop.
template<typename Device>
std::shared_ptr<Device> let_go_elsewhere(std::shared_ptr<Work> work, std::shared_ptr<Device> device)
{
    Device* const plain = device.get();
    return std::shared_ptr<Device>(plain, [work = std::move(work), held = std::move(device)](Device*) mutable {
        work->add([gone = std::move(held)] {});
    });
}

// One camera of the machine's, for all who look through it.
class SharedCamera final : public platform::Camera {
public:
    Frame latest() override
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (m_camera) {
            Frame const now = m_camera->latest();
            if (now.picture && now.serial != m_taken) {
                m_taken = now.serial;
                m_frame.picture = now.picture;
                ++m_frame.serial;
            }
        }
        return m_frame;
    }
    platform::CameraMode mode() const override
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_mode;
    }
    bool ok() const override
    {
        std::lock_guard<std::mutex> const lock(m_mutex);
        return m_starting || (m_camera && m_camera->ok());
    }

    // On the hub's thread. The camera is stopped before it is started
    // another way: a device runs one way at a time. The last picture stands
    // meanwhile, and what ran before runs again if the new way fails.
    bool start(CaptureSource const& source, std::string const& id, platform::CameraMode const& mode, std::string& error)
    {
        std::shared_ptr<platform::Camera> before;
        platform::CameraMode ran;
        {
            std::lock_guard<std::mutex> const lock(m_mutex);
            before = std::exchange(m_camera, nullptr);
            ran = m_mode;
            m_starting = true;
        }
        bool const had_one = before != nullptr;
        before.reset();
        std::shared_ptr<platform::Camera> opened = source.open_camera(id, mode, error);
        bool const started = opened != nullptr;
        if (!opened && had_one) {
            std::string ignored;
            opened = source.open_camera(id, ran, ignored);
        }
        std::lock_guard<std::mutex> const lock(m_mutex);
        if (opened)
            m_mode = opened->mode();
        m_camera = std::move(opened);
        m_taken = 0;
        m_starting = false;
        return started;
    }

private:
    mutable std::mutex m_mutex;
    std::shared_ptr<platform::Camera> m_camera;
    platform::CameraMode m_mode;
    std::uint64_t m_taken = 0; // the camera's own count, which begins again with it
    Frame m_frame;
    bool m_starting = false;
};

class CaptureHub final : public platform::CaptureDevices {
public:
    explicit CaptureHub(CaptureSource source)
        : m_source(source)
    {
    }
    ~CaptureHub() override { m_work->end(); }

    void list(std::function<void(std::vector<platform::CaptureDevice>)> done) override
    {
        m_work->add([source = m_source, done = std::move(done)] { done(source.list()); });
    }

    void open_camera(std::string const& id, platform::CameraMode const& mode,
        std::function<void(std::shared_ptr<platform::Camera>, std::string error)> done) override
    {
        m_work->add([source = m_source, work = m_work, cameras = m_cameras, id, mode, done = std::move(done)] {
            // (One that is only waiting to be let go is taken up again.)
            std::weak_ptr<SharedCamera>& known = (*cameras)[id];
            std::shared_ptr<SharedCamera> shared = known.lock();
            std::string error;
            platform::CameraMode wanted = mode;
            if (shared && shared->ok()) {
                platform::CameraMode const has = shared->mode();
                if (has.width >= mode.width && has.height >= mode.height && has.rate + 0.5 >= mode.rate)
                    return done(let_go_elsewhere<platform::Camera>(work, std::move(shared)), {});
                wanted = covering(source, id, has, mode);
            } else {
                shared = std::make_shared<SharedCamera>();
                known = shared;
            }
            if (!shared->start(source, id, wanted, error))
                return done(nullptr, std::move(error));
            done(let_go_elsewhere<platform::Camera>(work, std::move(shared)), {});
        });
    }

    void open_microphone(std::string const& id, std::function<void(std::shared_ptr<platform::Microphone>, std::string error)> done) override
    {
        // (The sound server shares a microphone by itself.)
        m_work->add([source = m_source, work = m_work, id, done = std::move(done)] {
            std::string error;
            std::shared_ptr<platform::Microphone> microphone = source.open_microphone(id, error);
            if (microphone)
                microphone = let_go_elsewhere(work, std::move(microphone));
            done(std::move(microphone), std::move(error));
        });
    }

private:
    // The smallest way of the camera's that is enough for both, or the new
    // one alone where none is.
    static platform::CameraMode covering(CaptureSource const& source, std::string const& id, platform::CameraMode const& has, platform::CameraMode const& wanted)
    {
        std::optional<platform::CameraMode> best;
        for (platform::CaptureDevice const& device : source.list()) {
            if (device.id != id)
                continue;
            for (platform::CameraMode const& mode : device.modes) {
                if (mode.width >= std::max(has.width, wanted.width) && mode.height >= std::max(has.height, wanted.height)
                    && mode.rate + 0.5 >= std::max(has.rate, wanted.rate) && (!best || mode.width * mode.height < best->width * best->height))
                    best = mode;
            }
        }
        return best.value_or(wanted);
    }

    CaptureSource m_source;
    std::shared_ptr<Work> m_work = std::make_shared<Work>();
    // Touched on the hub's thread alone.
    std::shared_ptr<std::map<std::string, std::weak_ptr<SharedCamera>>> m_cameras
        = std::make_shared<std::map<std::string, std::weak_ptr<SharedCamera>>>();
};

}

std::shared_ptr<platform::CaptureDevices> make_capture_hub(CaptureSource source) { return std::make_shared<CaptureHub>(source); }

}
