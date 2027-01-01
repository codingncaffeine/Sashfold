// The cameras and microphones as a page reaches them: every question, answer
// and telling as bytes, over devices that are not there, and what a page may
// not do with them.

#include "Test.h"

#include "platform/SharedMemory.h"
#include "ui/CaptureDoor.h"

#include <algorithm>

using namespace sashfold;
using namespace sashfold::ui;

namespace {

template<typename OneOf> void there_and_back(std::vector<OneOf> const& all)
{
    CHECK_EQ(all.size(), std::variant_size_v<OneOf>);
    for (std::size_t i = 0; i < all.size(); ++i) {
        CHECK_EQ(all[i].index(), i);
        std::vector<std::uint8_t> bytes = encode_one_of(all[i]);
        CHECK(decode_one_of<OneOf>(bytes.data(), bytes.size()) == all[i]);
        for (std::size_t size = 0; size < bytes.size(); ++size)
            CHECK(!decode_one_of<OneOf>(bytes.data(), size));
        bytes.push_back(0);
        CHECK(!decode_one_of<OneOf>(bytes.data(), bytes.size()));
    }
}

template<typename Wanted> std::optional<Wanted> asked(capture::Connection& connection, capture::Question const& question, std::shared_ptr<platform::SharedBlock>* block = nullptr)
{
    capture::Answered answered = connection.answer(encode_one_of(question));
    std::optional<capture::Answer> const answer = decode_one_of<capture::Answer>(answered.bytes.data(), answered.bytes.size());
    CHECK(answer.has_value());
    if (block)
        *block = answered.block;
    Wanted const* const wanted = answer ? std::get_if<Wanted>(&*answer) : nullptr;
    return wanted ? std::optional(*wanted) : std::nullopt;
}

double now = 1000;

struct Page {
    std::shared_ptr<capture::Connection> connection = std::make_shared<capture::Connection>(platform::virtual_capture_devices([] { return now; }));
    capture::Asking asking { connection };
    std::shared_ptr<platform::CaptureDevices> devices = asking.devices_for("https://a.test");
    std::string error;

    std::vector<platform::CaptureDevice> list()
    {
        std::vector<platform::CaptureDevice> found;
        devices->list([&](std::vector<platform::CaptureDevice> are) { found = std::move(are); });
        return found;
    }
    std::shared_ptr<platform::Camera> camera(std::string const& id, platform::CameraMode const& mode = { 640, 480, 30 })
    {
        std::shared_ptr<platform::Camera> opened;
        devices->open_camera(id, mode, [&](std::shared_ptr<platform::Camera> one, std::string why) { opened = std::move(one); error = std::move(why); });
        return opened;
    }
    std::shared_ptr<platform::Microphone> microphone(std::string const& id)
    {
        std::shared_ptr<platform::Microphone> opened;
        devices->open_microphone(id, [&](std::shared_ptr<platform::Microphone> one, std::string why) { opened = std::move(one); error = std::move(why); });
        return opened;
    }
};

void messages()
{
    platform::CaptureDevice device;
    device.kind = platform::CaptureDevice::Kind::Camera;
    device.id = "a";
    device.modes = { { 640, 480, 29.97 } };
    there_and_back<capture::Question>({ capture::Any {}, capture::List { 1 }, capture::OpenCamera { 2, "https://a.test", "a", { 640, 480, 29.97 } }, capture::OpenMicrophone { 3, "https://a.test", "b" },
        capture::Look { 4, 5 }, capture::Listen { 6, 7, 8 }, capture::How { 9 }, capture::LetGo { 10, 11 }, capture::Close { 12 } });
    there_and_back<capture::Answer>({ capture::Refused {}, capture::Says { true }, capture::Seen { capture::Picture { 1, 1, 1, { 1, 2, 3, 4 } } },
        capture::Heard { 2, { 0.5F, -0.5F } }, capture::Is { true, { 1, 2, 3 }, 4 } });
    there_and_back<capture::Told>({ capture::DevicesAre { 1, { device } }, capture::CameraOpened { 2, 3, "why" },
        capture::MicrophoneOpened { 4, capture::MicrophoneOpened::One { 5, 48000, 2 }, capture::MicrophoneOpened::One { 6, 48000, 1 }, "why" } });
}

// A page opens what it was given, once for each time, and nothing else.
void leave()
{
    Page page;
    CHECK(page.devices != nullptr);
    page.connection->allow(true, true, false);
    CHECK(!page.camera("virtual-camera-1")); // not one it was told of
    CHECK_EQ(page.list().size(), 5u);
    CHECK(!page.camera("virtual-camera-1", { 20000, 20000, 30 })); // no way of the camera's
    CHECK(!page.camera("virtual-display", { 1280, 720, 30 }));
    CHECK(!page.camera("virtual-microphone-1"));
    CHECK(!page.microphone("virtual-display-sound"));
    std::shared_ptr<platform::Camera> const camera = page.camera("virtual-camera-1");
    CHECK(camera != nullptr);
    CHECK(!page.camera("virtual-camera-2"));
    CHECK(page.microphone("virtual-microphone-1") != nullptr);
    CHECK(!page.microphone("virtual-microphone-1"));
    CHECK(!page.error.empty());
    // The same camera run another way needs no new leave, while it is open.
    CHECK(page.camera("virtual-camera-1", { 1280, 720, 30 }) != nullptr);
    CHECK_EQ(page.connection->open(), 1u);

    page.connection->allow(false, false, true);
    CHECK(page.camera("virtual-display", { 1280, 720, 30 }) != nullptr);
    CHECK(page.microphone("virtual-display-sound") != nullptr);

    // The reader stops it: the devices are closed, and the leave is gone.
    page.connection->allow(true, true, false);
    CHECK(camera->ok());
    page.connection->close_all();
    CHECK(!camera->ok());
    CHECK_EQ(page.connection->open(), 0u);
    CHECK(!page.camera("virtual-camera-1"));

    // What the reader allowed the site for good, and no other site or device.
    page.connection->set_allowed([](std::string const& site, std::string_view permission) { return site == "https://a.test" && permission == "camera"; });
    CHECK(page.camera("virtual-camera-1") != nullptr);
    CHECK(page.camera("virtual-camera-2") != nullptr);
    CHECK(!page.camera("virtual-display", { 1280, 720, 30 }));
    CHECK(!page.microphone("virtual-microphone-1"));
    page.devices = page.asking.devices_for("https://b.test");
    CHECK(!page.camera("virtual-camera-1"));

    page.connection->set_devices(nullptr);
    CHECK(!page.asking.devices_for("https://a.test"));
    CHECK(page.list().empty());
}

void pictures()
{
    Page page;
    page.list();
    page.connection->allow(true, false, false);
    std::shared_ptr<platform::Camera> camera = page.camera("virtual-camera-1");
    std::shared_ptr<platform::Camera> direct;
    platform::virtual_capture_devices([] { return now; })->open_camera("virtual-camera-1", { 640, 480, 30 }, [&](std::shared_ptr<platform::Camera> one, std::string) { direct = std::move(one); });
    CHECK(camera && direct);
    if (!camera || !direct)
        return;
    CHECK(camera->mode() == (platform::CameraMode { 640, 480, 30 }));
    std::vector<std::shared_ptr<Bitmap const>> kept;
    std::vector<std::vector<std::uint8_t>> were;
    for (int i = 0; i < 40; ++i, now += 100) {
        platform::Camera::Frame const frame = camera->latest();
        CHECK(frame.picture && frame.picture->pixels() == direct->latest().picture->pixels());
        CHECK_EQ(frame.serial, direct->latest().serial);
        CHECK(camera->latest().picture == frame.picture); // nothing newer: the same one
        kept.push_back(frame.picture);
        were.emplace_back(frame.picture->pixels().begin(), frame.picture->pixels().end());
    }
    // However many a page keeps, each stays as it was.
    for (std::size_t i = 0; i < kept.size(); ++i)
        CHECK(std::equal(were[i].begin(), were[i].end(), kept[i]->pixels().begin(), kept[i]->pixels().end()));
    std::shared_ptr<Bitmap const> const last = kept.back();
    camera.reset();
    CHECK_EQ(page.connection->open(), 0u);
    CHECK(std::equal(were.back().begin(), were.back().end(), last->pixels().begin()));
}

// A page that does not play fair: it says nothing of what it let go, and asks
// past what there is.
void unfair()
{
    Page page;
    page.list();
    page.connection->allow(true, true, false);
    std::uint64_t camera = 0;
    std::uint64_t microphone = 0;
    page.connection->tell([&](std::vector<std::uint8_t> const& bytes) {
        std::optional<capture::Told> const told = decode_one_of<capture::Told>(bytes.data(), bytes.size());
        if (told && std::holds_alternative<capture::CameraOpened>(*told))
            camera = std::get<capture::CameraOpened>(*told).device;
        else if (told && std::holds_alternative<capture::MicrophoneOpened>(*told) && std::get<capture::MicrophoneOpened>(*told).microphone)
            microphone = std::get<capture::MicrophoneOpened>(*told).microphone->device;
    });
    asked<capture::Says>(*page.connection, capture::OpenCamera { 1, "", "virtual-camera-1", { 640, 480, 30 } });
    asked<capture::Says>(*page.connection, capture::OpenMicrophone { 2, "", "virtual-microphone-1" });
    CHECK(camera != 0 && microphone != 0);
    std::vector<std::shared_ptr<platform::SharedBlock>> blocks;
    for (std::size_t i = 0; i < capture::most_held * 2; ++i, now += 100) {
        std::shared_ptr<platform::SharedBlock> block;
        std::optional<capture::Seen> const seen = asked<capture::Seen>(*page.connection, capture::Look { camera, 0 }, &block);
        CHECK(seen.has_value());
        CHECK_EQ(block != nullptr, i < capture::most_held);
        CHECK(std::find(blocks.begin(), blocks.end(), block) == blocks.end() || !block);
        if (block)
            blocks.push_back(block);
    }
    asked<capture::Says>(*page.connection, capture::LetGo { camera, 12345 });
    CHECK(!asked<capture::Heard>(*page.connection, capture::Listen { camera, 0, 16 }));
    CHECK(!asked<capture::Seen>(*page.connection, capture::Look { microphone, 0 }));
    CHECK(!asked<capture::Heard>(*page.connection, capture::Listen { microphone, 0, capture::most_frames + 1 }));
    CHECK(asked<capture::Heard>(*page.connection, capture::Listen { microphone, ~std::uint64_t { 0 }, 16 }).has_value());
    CHECK(!asked<capture::Is>(*page.connection, capture::How { 999 }));
    capture::Answered const nonsense = page.connection->answer({ 200, 1, 2 });
    CHECK(nonsense.bytes == encode_one_of(capture::Answer {}));
    // Closed, and opened again: no block the page has is written again.
    std::vector<std::uint8_t> const was(blocks.back()->bytes().begin(), blocks.back()->bytes().end());
    asked<capture::Says>(*page.connection, capture::Close { camera });
    page.connection->allow(true, false, false);
    asked<capture::Says>(*page.connection, capture::OpenCamera { 3, "", "virtual-camera-2", { 640, 480, 30 } });
    std::shared_ptr<platform::SharedBlock> block;
    asked<capture::Seen>(*page.connection, capture::Look { camera, 0 }, &block);
    CHECK(block && std::find(blocks.begin(), blocks.end(), block) == blocks.end());
    CHECK(std::equal(was.begin(), was.end(), blocks.back()->bytes().begin()));
}

void sound()
{
    Page page;
    page.list();
    page.connection->allow(false, true, false);
    std::shared_ptr<platform::Microphone> const microphone = page.microphone("virtual-microphone-1");
    CHECK(microphone != nullptr);
    if (!microphone)
        return;
    CHECK_EQ(microphone->rate(), 48000u);
    CHECK_EQ(microphone->channels(), 2u);
    CHECK(microphone->ok() && !microphone->played());
    std::uint64_t at = microphone->recorded();
    std::uint64_t direct_at = 0;
    std::shared_ptr<platform::Microphone> direct;
    platform::virtual_capture_devices([] { return now; })->open_microphone("virtual-microphone-1", [&](std::shared_ptr<platform::Microphone> one, std::string) { direct = std::move(one); });
    now += 1000;
    // More than one answer carries.
    std::vector<float> heard(100000);
    std::vector<float> wanted(100000);
    CHECK_EQ(microphone->read(at, heard), 48000u);
    CHECK_EQ(direct->read(direct_at, wanted), 48000u);
    CHECK(heard == wanted);
    CHECK_EQ(at, 48000u);
    CHECK_EQ(microphone->read(at, heard), 0u);
}

}

int main()
{
    messages();
    leave();
    pictures();
    unfair();
    sound();
    return sashfold::test::report("test_capture_door");
}
