#include "ui/CaptureDoor.h"

#include "platform/SharedMemory.h"
#include "ui/PicturePool.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <utility>

namespace sashfold::ui::capture {

// --- The window's side ---

namespace {

// A page's use of one camera or microphone.
struct Opened {
    std::shared_ptr<platform::Camera> camera;
    std::shared_ptr<platform::Microphone> microphone;
    std::string id;

    // A camera's pictures: one look at a time.
    std::mutex looking;
    PicturePool pool;
    std::map<std::uint64_t, std::shared_ptr<LentBlock>> held; // by the page
};

}

struct Connection::Kept : std::enable_shared_from_this<Connection::Kept> {
    mutable std::mutex mutex; // over everything here; no device is called under it
    std::shared_ptr<platform::CaptureDevices> devices;
    std::function<void(std::vector<std::uint8_t>)> tell;
    std::function<bool(std::string const&, std::string_view)> allowed;
    std::vector<platform::CaptureDevice> listed; // as the page was last told
    std::map<std::uint64_t, std::shared_ptr<Opened>> open;
    std::uint64_t last = 0;
    std::size_t opening = 0;
    std::uint64_t stopped = 0; // how many times the reader stopped it
    // What the page may still open.
    unsigned cameras = 0;
    unsigned microphones = 0;
    unsigned displays = 0;
    unsigned display_sounds = 0;

    void say(Told const& told) const
    {
        std::function<void(std::vector<std::uint8_t>)> to;
        {
            std::lock_guard const lock(mutex);
            to = tell;
        }
        if (to)
            to(encode_one_of(told));
    }

    std::shared_ptr<Opened> opened(std::uint64_t number) const
    {
        std::lock_guard const lock(mutex);
        auto const found = open.find(number);
        return found == open.end() ? nullptr : found->second;
    }

    std::uint64_t add(std::shared_ptr<Opened> one) // under the lock
    {
        open.emplace(++last, std::move(one));
        return last;
    }

    // Whether the page may open the device now, which takes up one of its
    // leaves: `taken` is that one, to be given back when the device will not
    // open. What the reader has allowed the site for good takes none, nor
    // does another way of running a camera it has open.
    bool may_open(std::string const& site, std::string const& id, platform::CameraMode const* mode, unsigned*& taken) // under the lock
    {
        taken = nullptr;
        if (open.size() + opening >= most_open)
            return false;
        for (platform::CaptureDevice const& device : listed) {
            bool const microphone = device.kind == platform::CaptureDevice::Kind::Microphone;
            bool const display = device.kind == platform::CaptureDevice::Kind::Display;
            if (mode) {
                if (microphone || device.id != id)
                    continue;
                if (std::find(device.modes.begin(), device.modes.end(), *mode) == device.modes.end())
                    return false;
                taken = display ? &displays : &cameras;
            } else if (microphone && device.id == id) {
                taken = &microphones;
            } else if (display && !device.sound.empty() && device.sound == id) {
                taken = &display_sounds;
            } else {
                continue;
            }
            if (*taken == 0) {
                taken = nullptr;
                if (!display && allowed && allowed(site, mode ? "camera" : "microphone"))
                    return true;
                return mode && std::any_of(open.begin(), open.end(), [&](auto const& one) { return one.second->camera && one.second->id == id; });
            }
            --*taken;
            return true;
        }
        return false;
    }

    Answer ask(Question const& question, std::shared_ptr<platform::SharedBlock>& block);
    void list(std::uint64_t number);
    void open_camera(OpenCamera const& asked);
    void open_microphone(OpenMicrophone const& asked);
    static Answer look(Opened& opened, std::uint64_t seen, std::shared_ptr<platform::SharedBlock>& block);
    static Answer listen(Opened const& opened, Listen const& asked);
};

Connection::Connection(std::shared_ptr<platform::CaptureDevices> devices)
    : m_kept(std::make_shared<Kept>())
{
    m_kept->devices = std::move(devices);
}

Connection::~Connection() { close_all(); }

void Connection::tell(std::function<void(std::vector<std::uint8_t>)> tell)
{
    std::lock_guard const lock(m_kept->mutex);
    m_kept->tell = std::move(tell);
}

void Connection::set_devices(std::shared_ptr<platform::CaptureDevices> devices)
{
    std::lock_guard const lock(m_kept->mutex);
    m_kept->devices.swap(devices);
}

void Connection::set_allowed(std::function<bool(std::string const& site, std::string_view permission)> allowed)
{
    std::lock_guard const lock(m_kept->mutex);
    m_kept->allowed = std::move(allowed);
}

void Connection::allow(bool camera, bool microphone, bool display)
{
    std::lock_guard const lock(m_kept->mutex);
    m_kept->cameras += camera;
    m_kept->microphones += microphone;
    m_kept->displays += display;
    m_kept->display_sounds += display;
}

void Connection::close_all()
{
    std::map<std::uint64_t, std::shared_ptr<Opened>> gone; // closed past the lock
    std::lock_guard const lock(m_kept->mutex);
    gone.swap(m_kept->open);
    m_kept->cameras = m_kept->microphones = m_kept->displays = m_kept->display_sounds = 0;
    ++m_kept->stopped;
}

std::size_t Connection::open() const
{
    std::lock_guard const lock(m_kept->mutex);
    return m_kept->open.size();
}

void Connection::Kept::list(std::uint64_t number)
{
    std::shared_ptr<platform::CaptureDevices> from;
    {
        std::lock_guard const lock(mutex);
        from = devices;
    }
    if (!from)
        return say(DevicesAre { number, {} });
    from->list([weak = weak_from_this(), number](std::vector<platform::CaptureDevice> found) {
        std::shared_ptr<Kept> const self = weak.lock();
        if (!self)
            return;
        {
            std::lock_guard const lock(self->mutex);
            self->listed = found;
        }
        self->say(DevicesAre { number, std::move(found) });
    });
}

void Connection::Kept::open_camera(OpenCamera const& asked)
{
    std::shared_ptr<platform::CaptureDevices> from;
    unsigned* taken = nullptr;
    std::uint64_t stops = 0;
    {
        std::lock_guard const lock(mutex);
        if (devices && may_open(asked.site, asked.id, &asked.mode, taken)) {
            from = devices;
            ++opening;
            stops = stopped;
        }
    }
    if (!from)
        return say(CameraOpened { asked.number, 0, "the page was not given this camera" });
    from->open_camera(asked.id, asked.mode, [weak = weak_from_this(), taken, stops, number = asked.number, id = asked.id](std::shared_ptr<platform::Camera> camera, std::string error) {
        std::shared_ptr<Kept> const self = weak.lock();
        if (!self)
            return;
        CameraOpened told { number, 0, std::move(error) };
        {
            std::lock_guard const lock(self->mutex);
            --self->opening;
            if (self->stopped != stops) {
                told.error = "the camera was stopped";
            } else if (camera) {
                auto one = std::make_shared<Opened>();
                one->camera = std::move(camera);
                one->id = id;
                told.device = self->add(std::move(one));
            } else if (taken) {
                ++*taken;
            }
        }
        self->say(told);
    });
}

void Connection::Kept::open_microphone(OpenMicrophone const& asked)
{
    std::shared_ptr<platform::CaptureDevices> from;
    unsigned* taken = nullptr;
    std::uint64_t stops = 0;
    {
        std::lock_guard const lock(mutex);
        if (devices && may_open(asked.site, asked.id, nullptr, taken)) {
            from = devices;
            ++opening;
            stops = stopped;
        }
    }
    if (!from)
        return say(MicrophoneOpened { asked.number, std::nullopt, std::nullopt, "the page was not given this microphone" });
    from->open_microphone(asked.id, [weak = weak_from_this(), taken, stops, number = asked.number, id = asked.id](std::shared_ptr<platform::Microphone> microphone, std::string error) {
        std::shared_ptr<Kept> const self = weak.lock();
        if (!self)
            return;
        MicrophoneOpened told { number, std::nullopt, std::nullopt, std::move(error) };
        {
            std::lock_guard const lock(self->mutex);
            --self->opening;
            auto const one_of = [&](std::shared_ptr<platform::Microphone> sound) {
                MicrophoneOpened::One one { 0, sound->rate(), sound->channels() };
                auto opened = std::make_shared<Opened>();
                opened->microphone = std::move(sound);
                opened->id = id;
                one.device = self->add(std::move(opened));
                return one;
            };
            if (self->stopped != stops) {
                told.error = "the microphone was stopped";
            } else if (microphone) {
                if (std::shared_ptr<platform::Microphone> played = microphone->played())
                    told.played = one_of(std::move(played));
                told.microphone = one_of(std::move(microphone));
            } else if (taken) {
                ++*taken;
            }
        }
        self->say(told);
    });
}

Answer Connection::Kept::look(Opened& opened, std::uint64_t seen, std::shared_ptr<platform::SharedBlock>& block)
{
    std::lock_guard const lock(opened.looking);
    platform::Camera::Frame const latest = opened.camera->latest();
    // (A page that holds as many as it may sees no newer one until it lets
    // one go.)
    if (!latest.picture || latest.serial == seen || opened.held.size() >= most_held)
        return Seen {};
    PixelView const pixels = latest.picture->pixels();
    Picture picture { latest.serial, latest.picture->width(), latest.picture->height(), {} };
    std::shared_ptr<LentBlock> lent = opened.held.contains(latest.serial) ? nullptr : opened.pool.block(pixels.size());
    if (lent) {
        std::memcpy(lent->bytes().data(), pixels.data(), pixels.size());
        block = lent->shared();
        opened.held.emplace(latest.serial, std::move(lent));
    } else {
        picture.bytes.assign(pixels.begin(), pixels.end());
    }
    return Seen { std::move(picture) };
}

Answer Connection::Kept::listen(Opened const& opened, Listen const& asked)
{
    unsigned const channels = opened.microphone->channels();
    Heard heard { asked.at, {} };
    heard.samples.resize(std::size_t { asked.frames } * channels);
    std::size_t const frames = opened.microphone->read(heard.at, heard.samples);
    heard.samples.resize(frames * channels);
    return heard;
}

Answer Connection::Kept::ask(Question const& question, std::shared_ptr<platform::SharedBlock>& block)
{
    if (std::holds_alternative<Any>(question)) {
        std::lock_guard const lock(mutex);
        return Says { devices != nullptr };
    }
    if (auto const* const asked = std::get_if<List>(&question)) {
        list(asked->number);
        return Says { true };
    }
    if (auto const* const asked = std::get_if<OpenCamera>(&question)) {
        open_camera(*asked);
        return Says { true };
    }
    if (auto const* const asked = std::get_if<OpenMicrophone>(&question)) {
        open_microphone(*asked);
        return Says { true };
    }
    if (auto const* const asked = std::get_if<Look>(&question)) {
        if (std::shared_ptr<Opened> const one = opened(asked->device); one && one->camera)
            return look(*one, asked->seen, block);
    } else if (auto const* const wanted = std::get_if<Listen>(&question)) {
        if (std::shared_ptr<Opened> const one = opened(wanted->device); one && one->microphone && wanted->frames <= most_frames)
            return listen(*one, *wanted);
    } else if (auto const* const how = std::get_if<How>(&question)) {
        if (std::shared_ptr<Opened> const one = opened(how->device)) {
            return one->camera ? Is { one->camera->ok(), one->camera->mode(), 0 }
                               : Is { one->microphone->ok(), {}, one->microphone->recorded() };
        }
    } else if (auto const* const let = std::get_if<LetGo>(&question)) {
        // (A page may hold a picture longer than its camera.)
        if (std::shared_ptr<Opened> const one = opened(let->device)) {
            std::lock_guard const lock(one->looking);
            one->held.erase(let->picture);
        }
        return Says { true };
    } else if (auto const* const close = std::get_if<Close>(&question)) {
        std::shared_ptr<Opened> gone; // closed past the lock
        std::lock_guard const lock(mutex);
        if (auto const found = open.find(close->device); found != open.end()) {
            gone = std::move(found->second);
            open.erase(found);
        }
        return Says { gone != nullptr };
    }
    return Refused {};
}

Answered Connection::answer(std::vector<std::uint8_t> const& bytes)
{
    Answered answered;
    std::optional<Question> const question = decode_one_of<Question>(bytes.data(), bytes.size());
    if (!question)
        std::cerr << "what a page asked of its cameras could not be read (" << bytes.size() << " bytes)\n";
    answered.bytes = encode_one_of(question ? m_kept->ask(*question, answered.block) : Answer {});
    return answered;
}

// --- The page's side ---

namespace {

template<typename Wanted> std::optional<Wanted> ask(Connection& connection, Question const& question, std::shared_ptr<platform::SharedBlock>* block = nullptr)
{
    Answered answered = connection.answer(encode_one_of(question));
    std::optional<Answer> answer = decode_one_of<Answer>(answered.bytes.data(), answered.bytes.size());
    Wanted* const wanted = answer ? std::get_if<Wanted>(&*answer) : nullptr;
    if (!wanted)
        return std::nullopt;
    if (block)
        *block = std::move(answered.block);
    return std::move(*wanted);
}

// A picture's block as the page reads it: the window hears when it no longer
// does.
class SeenBlock final : public PixelBlock {
public:
    SeenBlock(std::shared_ptr<platform::SharedBlock> block, std::shared_ptr<Connection> connection, LetGo let_go, std::shared_ptr<std::atomic<std::size_t>> held)
        : m_block(std::move(block))
        , m_connection(std::move(connection))
        , m_let_go(let_go)
        , m_held(std::move(held))
    {
        ++*m_held;
    }
    ~SeenBlock() override
    {
        m_block.reset();
        --*m_held;
        ask<Says>(*m_connection, m_let_go);
    }
    std::span<std::uint8_t> bytes() override { return m_block->bytes(); }

private:
    std::shared_ptr<platform::SharedBlock> m_block;
    std::shared_ptr<Connection> m_connection;
    LetGo m_let_go;
    std::shared_ptr<std::atomic<std::size_t>> m_held;
};

class AskingCamera final : public platform::Camera {
public:
    AskingCamera(std::shared_ptr<Connection> connection, std::uint64_t device)
        : m_connection(std::move(connection))
        , m_device(device)
    {
    }
    ~AskingCamera() override { ask<Says>(*m_connection, Close { m_device }); }

    Frame latest() override
    {
        std::lock_guard const lock(m_mutex);
        std::shared_ptr<platform::SharedBlock> block;
        std::optional<Seen> seen = ask<Seen>(*m_connection, Look { m_device, m_frame.serial }, &block);
        if (!seen || !seen->picture)
            return m_frame;
        Picture& picture = *seen->picture;
        std::uint64_t const size = picture.width > 0 && picture.height > 0 ? std::uint64_t { 4 } * static_cast<std::uint32_t>(picture.width) * static_cast<std::uint32_t>(picture.height) : 0;
        std::shared_ptr<Bitmap const> shown;
        if (block) {
            auto held = std::make_shared<SeenBlock>(std::move(block), m_connection, LetGo { m_device, picture.serial }, m_held);
            if (size == 0 || held->bytes().size() < size)
                return m_frame;
            Bitmap lying(picture.width, picture.height, std::move(held));
            // One who keeps many of them (a recording that falls behind)
            // has them in memory of its own, and the camera goes on.
            shown = *m_held > most_held / 2 ? std::make_shared<Bitmap const>(std::as_const(lying)) : std::make_shared<Bitmap const>(std::move(lying));
        } else if (size != 0 && picture.bytes.size() == size) {
            shown = std::make_shared<Bitmap const>(picture.width, picture.height, std::move(picture.bytes));
        } else {
            return m_frame;
        }
        m_frame = { std::move(shown), picture.serial };
        return m_frame;
    }
    platform::CameraMode mode() const override { return ask<Is>(*m_connection, How { m_device }).value_or(Is {}).mode; }
    bool ok() const override { return ask<Is>(*m_connection, How { m_device }).value_or(Is {}).ok; }

private:
    std::shared_ptr<Connection> m_connection;
    std::uint64_t m_device;
    std::shared_ptr<std::atomic<std::size_t>> m_held = std::make_shared<std::atomic<std::size_t>>(0);
    std::mutex m_mutex;
    Frame m_frame;
};

class AskingMicrophone final : public platform::Microphone {
public:
    AskingMicrophone(std::shared_ptr<Connection> connection, MicrophoneOpened::One const& one, std::shared_ptr<platform::Microphone> played)
        : m_connection(std::move(connection))
        , m_one(one)
        , m_played(std::move(played))
    {
    }
    ~AskingMicrophone() override { ask<Says>(*m_connection, Close { m_one.device }); }

    unsigned rate() const override { return m_one.rate; }
    unsigned channels() const override { return m_one.channels; }
    std::uint64_t recorded() const override
    {
        // (One that is closed stays where it was.)
        if (std::optional<Is> const is = ask<Is>(*m_connection, How { m_one.device }))
            m_recorded = is->recorded;
        return m_recorded;
    }
    std::size_t read(std::uint64_t& at, std::span<float> interleaved) override
    {
        std::size_t done = 0;
        std::size_t const wanted = interleaved.size() / m_one.channels;
        while (done < wanted) {
            auto const now = static_cast<std::uint32_t>(std::min<std::size_t>(wanted - done, most_frames));
            std::optional<Heard> const heard = ask<Heard>(*m_connection, Listen { m_one.device, at, now });
            if (!heard)
                break;
            std::size_t const frames = std::min<std::size_t>(heard->samples.size() / m_one.channels, now);
            std::copy_n(heard->samples.begin(), frames * m_one.channels, interleaved.begin() + static_cast<std::ptrdiff_t>(done * m_one.channels));
            at = heard->at;
            done += frames;
            if (frames < now)
                break;
        }
        return done;
    }
    bool ok() const override { return ask<Is>(*m_connection, How { m_one.device }).value_or(Is {}).ok; }
    std::shared_ptr<platform::Microphone> played() const override { return m_played; }

private:
    std::shared_ptr<Connection> m_connection;
    MicrophoneOpened::One m_one;
    std::shared_ptr<platform::Microphone> m_played;
    mutable std::atomic<std::uint64_t> m_recorded = 0;
};

template<typename Done> std::function<Done> taken(std::mutex& mutex, std::map<std::uint64_t, std::function<Done>>& among, std::uint64_t number)
{
    std::lock_guard const lock(mutex);
    auto found = among.extract(number);
    return found ? std::move(found.mapped()) : std::function<Done> {};
}

}

// Who waits for an answer, by its number; each hears it once.
struct Asking::Waiting {
    std::mutex mutex;
    std::uint64_t last = 0;
    std::map<std::uint64_t, std::function<void(std::vector<platform::CaptureDevice>)>> lists;
    std::map<std::uint64_t, std::function<void(std::shared_ptr<platform::Camera>, std::string)>> cameras;
    std::map<std::uint64_t, std::function<void(std::shared_ptr<platform::Microphone>, std::string)>> microphones;

    template<typename Done> std::uint64_t wait(std::map<std::uint64_t, Done>& among, Done done)
    {
        std::lock_guard const lock(mutex);
        among.emplace(++last, std::move(done));
        return last;
    }

    void hear(std::shared_ptr<Connection> const& connection, Told& told)
    {
        if (auto* const are = std::get_if<DevicesAre>(&told)) {
            if (auto const done = taken(mutex, lists, are->number))
                done(std::move(are->devices));
        } else if (auto* const camera = std::get_if<CameraOpened>(&told)) {
            std::shared_ptr<platform::Camera> opened;
            if (camera->device != 0)
                opened = std::make_shared<AskingCamera>(connection, camera->device);
            if (auto const done = taken(mutex, cameras, camera->number))
                done(std::move(opened), std::move(camera->error));
        } else if (auto* const sound = std::get_if<MicrophoneOpened>(&told)) {
            auto const made = [&](std::optional<MicrophoneOpened::One> const& one, std::shared_ptr<platform::Microphone> played) -> std::shared_ptr<platform::Microphone> {
                return one && one->channels != 0 ? std::make_shared<AskingMicrophone>(connection, *one, std::move(played)) : nullptr;
            };
            std::shared_ptr<platform::Microphone> opened = made(sound->microphone, made(sound->played, nullptr));
            if (auto const done = taken(mutex, microphones, sound->number))
                done(std::move(opened), std::move(sound->error));
        }
    }
};

class Asking::Devices final : public platform::CaptureDevices {
public:
    Devices(std::shared_ptr<Connection> connection, std::shared_ptr<Waiting> waiting, std::string site)
        : m_connection(std::move(connection))
        , m_waiting(std::move(waiting))
        , m_site(std::move(site))
    {
    }

    void list(std::function<void(std::vector<platform::CaptureDevice>)> done) override
    {
        ask<Says>(*m_connection, List { m_waiting->wait(m_waiting->lists, std::move(done)) });
    }
    void open_camera(std::string const& id, platform::CameraMode const& mode, std::function<void(std::shared_ptr<platform::Camera>, std::string)> done) override
    {
        ask<Says>(*m_connection, OpenCamera { m_waiting->wait(m_waiting->cameras, std::move(done)), m_site, id, mode });
    }
    void open_microphone(std::string const& id, std::function<void(std::shared_ptr<platform::Microphone>, std::string)> done) override
    {
        ask<Says>(*m_connection, OpenMicrophone { m_waiting->wait(m_waiting->microphones, std::move(done)), m_site, id });
    }

private:
    std::shared_ptr<Connection> m_connection;
    std::shared_ptr<Waiting> m_waiting;
    std::string m_site;
};

Asking::Asking(std::shared_ptr<Connection> connection)
    : m_connection(std::move(connection))
    , m_waiting(std::make_shared<Waiting>())
{
    // (The connection is held by what was opened through it, not by what it
    // tells: it ends with the page.)
    m_connection->tell([waiting = m_waiting, connection = std::weak_ptr<Connection>(m_connection)](std::vector<std::uint8_t> const& bytes) {
        std::shared_ptr<Connection> const its = connection.lock();
        std::optional<Told> told = decode_one_of<Told>(bytes.data(), bytes.size());
        if (its && told)
            waiting->hear(its, *told);
    });
}

std::shared_ptr<platform::CaptureDevices> Asking::devices_for(std::string site) const
{
    if (!ask<Says>(*m_connection, Any {}).value_or(Says {}).yes)
        return nullptr;
    return std::make_shared<Devices>(m_connection, m_waiting, std::move(site));
}

}
