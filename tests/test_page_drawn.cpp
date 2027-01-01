#include "Test.h"

#include "gpu/MadePictures.h"
#include "gpu/YuvPicture.h"
#include "media/Yuv.h"
#include "platform/SharedMemory.h"
#include "ui/PageDrawn.h"

#include <cstring>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

// What a page shows, said as a message and read from it: the same to the last
// pixel, no picture sent twice, no memory painted in while the window may draw
// it, and nothing read from a message that is not right.

using namespace sashfold;
using namespace sashfold::ui;

namespace {

// Makes pictures of no GPU: what is said of them is all there is.
bool pretend(gpu::MadePictures::Kind, int width, int height, gpu::SharedPlanes::Plane& into)
{
    into = { -1, static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 4u, 3, width, height };
    return true;
}

std::shared_ptr<Bitmap> painted(PicturePool& pool, int width, int height, std::uint8_t shade)
{
    return pool.picture(width, height, Color::rgba(shade, static_cast<std::uint8_t>(255 - shade), 7, 255));
}

bool same(std::shared_ptr<Bitmap const> const& a, std::shared_ptr<Bitmap const> const& b)
{
    return a && b && a->width() == b->width() && a->height() == b->height() && a->pixels() == b->pixels();
}

// A video's frame as a decoder makes it, no two rows or columns alike.
std::shared_ptr<gpu::YuvPicture const> decoded_frame(int width, int height, int shade, media::YuvColour colors = {})
{
    media::Nv12Picture picture;
    picture.width = width;
    picture.height = height;
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            picture.luma.push_back(static_cast<std::uint8_t>(20 + (x * 3 + y * 5 + shade * 31) % 200));
    for (int y = 0; y < picture.chroma_height(); ++y)
        for (int x = 0; x < picture.chroma_width() * 2; ++x)
            picture.chroma.push_back(static_cast<std::uint8_t>(60 + (x * 7 + y * 11 + shade) % 130));
    return media::decoded_picture(std::move(picture), colors);
}

// The same bytes, and the same colors made of them, by either way.
bool same(std::shared_ptr<gpu::YuvPicture const> const& a, std::shared_ptr<gpu::YuvPicture const> const& b)
{
    return a && b && a->width == b->width && a->height == b->height && a->chroma_width == b->chroma_width && a->chroma_height == b->chroma_height
        && a->luma_bytes() == b->luma_bytes() && a->chroma_bytes() == b->chroma_bytes() && std::memcmp(a->to_rgb, b->to_rgb, sizeof a->to_rgb) == 0
        && a->rgba().pixels() == b->rgba().pixels();
}

// One of everything a page may show apart.
std::shared_ptr<ScrollPicture> everything(PicturePool& pool)
{
    auto made = std::make_shared<ScrollPicture>();
    for (int band = 0; band < 3; ++band)
        made->bands.emplace_back(band * 128, BandPicture { painted(pool, 400, 128, static_cast<std::uint8_t>(40 * band)), nullptr });
    made->fixed = painted(pool, 400, 300, 9);
    made->over = painted(pool, 2, 18, 200); // a caret
    made->over_rect = { 10, 20, 2, 18 };
    made->thumb = painted(pool, 8, 60, 90);
    made->thumb_rect = { 390, 4, 8, 60 };
    auto motion = std::make_shared<PlaneMotion>();
    motion->first_ms = 100;
    motion->step_ms = 16;
    motion->repeats = true;
    motion->to_page = { plane_moved(5, 6), plane_moved(7, 8) };
    motion->opacity = { 1, 0.5f };
    made->planes.push_back({ painted(pool, 100, 100, 3), 1.5, -2.5, motion, Rect { 1, 2, 90, 80 } });
    made->planes.push_back({ painted(pool, 100, 100, 4), 0, 0, motion, std::nullopt });
    made->frame_ms = 108;
    ShownScroller scroller;
    scroller.key = 77;
    scroller.port = { 20, 30, 200, 100 };
    scroller.clip = Rect { 20, 30, 190, 90 };
    scroller.content_x = 21;
    scroller.offset_y = 12;
    scroller.max_y = 156;
    scroller.holds_push = true;
    scroller.bands.emplace_back(0, painted(pool, 190, 128, 30));
    scroller.track = { 200, 30, 10, 100 };
    scroller.thumb = painted(pool, 6, 40, 50);
    scroller.thumb_now = { 202, 35, 6, 40 };
    scroller.thumb_first_y = 32;
    scroller.thumb_last_y = 88;
    made->scrollers.push_back(std::move(scroller));
    made->in_parts = true;
    made->scroll_y = 40;
    made->max_scroll = 84;
    made->wheels_applied = 5;
    made->wheel_regions = { { 1, 2, 3, 4 } };
    return made;
}

PageDrawn in_parts(std::shared_ptr<ScrollPicture const> const& scroll)
{
    return { std::make_shared<PagePicture const>(scroll, 400, 300, Color::rgb(255, 255, 255)), scroll, nullptr };
}

void what_is_said_is_what_is_read()
{
    PictureSender sender;
    PictureReader reader(sender.let_go());
    std::shared_ptr<ScrollPicture const> const scroll = everything(sender.pool());
    PageDrawn const now = in_parts(scroll);
    std::optional<PageDrawn> const read = reader.read(sender.say(now));
    CHECK(read && read->scroll && read->picture);
    if (!read || !read->scroll || !read->picture)
        return;
    ScrollPicture const& is = *read->scroll;
    CHECK_EQ(is.bands.size(), 3u);
    for (std::size_t i = 0; i < is.bands.size() && i < 3; ++i) {
        CHECK_EQ(is.bands[i].first, scroll->bands[i].first);
        CHECK(same(is.bands[i].second.bitmap, scroll->bands[i].second.bitmap));
        // In the same memory: nothing was copied.
        CHECK(is.bands[i].second.bitmap->pixels().data() == scroll->bands[i].second.bitmap->pixels().data());
    }
    CHECK(same(is.fixed, scroll->fixed));
    CHECK(same(is.over, scroll->over));
    CHECK(is.over_rect == scroll->over_rect);
    CHECK(same(is.thumb, scroll->thumb));
    CHECK_EQ(is.planes.size(), 2u);
    CHECK(is.planes.size() == 2 && is.planes[0].motion && is.planes[0].motion == is.planes[1].motion);
    CHECK(is.planes.size() == 2 && is.planes[0].motion && is.planes[0].motion->to_page == scroll->planes[0].motion->to_page);
    CHECK(is.planes.size() == 2 && is.planes[0].clip == scroll->planes[0].clip && !is.planes[1].clip);
    CHECK_EQ(is.scrollers.size(), 1u);
    CHECK(is.scrollers.size() == 1 && is.scrollers[0].key == 77 && is.scrollers[0].bands.size() == 1 && same(is.scrollers[0].bands[0].second, scroll->scrollers[0].bands[0].second));
    CHECK(is.scrollers.size() == 1 && is.scrollers[0].thumb_y(156) == 88);
    CHECK(is.in_parts && is.scroll_y == 40 && is.wheels_applied == 5 && is.wheel_regions == scroll->wheel_regions);
    CHECK_EQ(is.page_foot, scroll->page_foot);
    CHECK(read->picture->parts() == read->scroll);
    CHECK(same(read->picture->get(), now.picture->get()));
    CHECK_EQ(sender.counts().copied, 0u);
}

void a_picture_is_sent_once()
{
    PictureSender sender;
    PictureReader reader(sender.let_go());
    std::shared_ptr<ScrollPicture> const first = everything(sender.pool());
    std::optional<PageDrawn> shown = reader.read(sender.say(in_parts(first)));
    CHECK(shown.has_value());
    std::uint64_t const sent = sender.counts().sent;
    // The same again, one band painted anew.
    auto second = std::make_shared<ScrollPicture>(*first);
    second->bands[1].second.bitmap = painted(sender.pool(), 400, 128, 250);
    SaidDrawn const said = sender.say(in_parts(second));
    CHECK_EQ(sender.counts().sent, sent + 1);
    CHECK_EQ(said.along.size(), 1u);
    std::optional<PageDrawn> const next = reader.read(said);
    CHECK(next && next->scroll);
    CHECK(next && next->scroll && next->scroll->bands[0].second.bitmap == shown->scroll->bands[0].second.bitmap);
    CHECK(next && next->scroll && same(next->scroll->bands[1].second.bitmap, second->bands[1].second.bitmap));
    // A video's new frame: the scroll picture is the very one it was.
    std::shared_ptr<gpu::YuvPicture const> const frame = decoded_frame(64, 32, 7);
    auto patches = std::make_shared<PicturePatches>();
    PicturePatch patch;
    patch.rect = { 5, 5, 64, 32 };
    patch.drawn = patch.rect;
    patch.decoded = frame;
    patches->push_back(patch);
    std::optional<PageDrawn> const with_video = reader.read(sender.say({ std::make_shared<PagePicture const>(painted(sender.pool(), 400, 300, 1)), second, patches }));
    CHECK(with_video && with_video->scroll == next->scroll);
    CHECK(with_video && with_video->patches && with_video->patches->size() == 1 && same(with_video->patches->front().decoded, frame));
    // And back to nothing.
    std::optional<PageDrawn> const none = reader.read(sender.say({}));
    CHECK(none && !none->picture && !none->scroll && !none->patches);
}

void video_frames_go_as_they_were_decoded()
{
    PictureSender sender;
    PictureReader reader(sender.let_go());
    auto const showing = [&](std::shared_ptr<gpu::YuvPicture const> frame) {
        auto patches = std::make_shared<PicturePatches>();
        PicturePatch patch;
        patch.rect = patch.drawn = { 0, 0, 64, 32 };
        patch.decoded = std::move(frame);
        patches->push_back(std::move(patch));
        return sender.say({ nullptr, nullptr, std::move(patches) });
    };
    auto const shown_of = [](std::optional<PageDrawn> const& drawn) {
        return drawn && drawn->patches && drawn->patches->size() == 1 ? drawn->patches->front().decoded : nullptr;
    };
    // A large one in a block, sides of an odd size, and every conversion.
    for (media::YuvColour const colors : { media::YuvColour { media::YuvMatrix::Bt709, false }, media::YuvColour { media::YuvMatrix::Bt601, true },
             media::YuvColour { media::YuvMatrix::Bt2020, false } }) {
        std::shared_ptr<gpu::YuvPicture const> const frame = decoded_frame(321, 181, 3, colors);
        SaidDrawn const said = showing(frame);
        CHECK_EQ(said.along.size(), 1u);
        CHECK(said.bytes.size() < 1000);
        std::shared_ptr<gpu::YuvPicture const> const came = shown_of(reader.read(said));
        CHECK(came && came->block);
        CHECK(same(came, frame));
    }
    // The block is written in again once the window has let its frame go, and
    // not before.
    static_cast<void>(reader.read(sender.say({})));
    CHECK_EQ(sender.held(), 0u);
    std::uint64_t const made = sender.pool().counts().made;
    std::shared_ptr<gpu::YuvPicture const> const first = decoded_frame(320, 180, 1);
    std::shared_ptr<gpu::YuvPicture const> const second = decoded_frame(320, 180, 2);
    std::shared_ptr<gpu::YuvPicture const> held = shown_of(reader.read(showing(first)));
    std::shared_ptr<gpu::YuvPicture const> const next = shown_of(reader.read(showing(second)));
    CHECK(same(held, first) && same(next, second));
    held = nullptr;
    CHECK(same(shown_of(reader.read(showing(first))), first));
    CHECK(sender.pool().counts().made <= made + 2);

    // One left on the GPU: the planes are said once, and the frame is the
    // decoder's again when the window has let it go.
    std::shared_ptr<gpu::MadePictures> const& made_there = gpu::made_pictures();
    gpu::DeviceIdentity device;
    device.device[5] = 9;
    made_there->set_maker(&device, device, pretend);
    std::shared_ptr<gpu::SharedPlanes const> planes = made_there->planes(device, 640, 368);
    CHECK(planes != nullptr);
    auto const left_there = [&](int crop_y) {
        auto frame = std::make_shared<gpu::YuvPicture>();
        frame->width = 640;
        frame->height = 360;
        frame->chroma_width = 320;
        frame->chroma_height = 180;
        frame->crop_y = crop_y;
        frame->on_gpu = planes;
        frame->lease = std::make_shared<int>(1);
        return frame;
    };
    std::shared_ptr<gpu::YuvPicture> there = left_there(8);
    std::weak_ptr<void> const lease = there->lease;
    SaidDrawn said = showing(there);
    there = nullptr;
    CHECK_EQ(said.along.size(), 0u);
    std::shared_ptr<gpu::YuvPicture const> came = shown_of(reader.read(said));
    CHECK(came && came->on_gpu && came->on_gpu != planes && came->on_gpu->device == planes->device && came->on_gpu->luma.width == 640
        && came->on_gpu->chroma.allocation_size == 320u * 184 * 4 && came->crop_y == 8);
    said = showing(left_there(0));
    CHECK_EQ(said.along.size(), 0u);
    std::shared_ptr<gpu::YuvPicture const> again = shown_of(reader.read(said));
    CHECK(again && came && again->on_gpu == came->on_gpu);
    static_cast<void>(reader.read(sender.say({})));
    CHECK(!lease.expired());
    came = nullptr;
    CHECK(lease.expired());
    // The window lets planes go when the decoder has.
    static_cast<void>(reader.read(sender.say({})));
    std::weak_ptr<gpu::SharedPlanes const> const known = again ? again->on_gpu : nullptr;
    again = nullptr;
    CHECK(!known.expired()); // (the decoder may use them again)
    std::shared_ptr<gpu::SharedPlanes const> const others = made_there->planes(device, 640, 368);
    planes = nullptr;
    static_cast<void>(reader.read(sender.say({})));
    CHECK(known.expired());
    // There are none as large as a page likes, and a frame in planes the
    // window did not make is refused.
    CHECK(!made_there->planes(device, 65536, 65536));
    auto const own = std::make_shared<gpu::SharedPlanes>();
    own->luma = { -1, std::uint64_t { 1 } << 40, 3, 65536, 65536 };
    own->chroma = { -1, std::uint64_t { 1 } << 40, 3, 32768, 32768 };
    planes = own;
    CHECK(!reader.read(showing(left_there(0))));
    auto const swapped = std::make_shared<gpu::SharedPlanes>();
    swapped->luma_number = others->chroma_number;
    swapped->chroma_number = others->luma_number;
    planes = swapped;
    CHECK(!reader.read(showing(left_there(0))));
    // So is one that runs over its planes.
    planes = others;
    CHECK(shown_of(reader.read(showing(left_there(8)))) != nullptr);
    CHECK(!reader.read(showing(left_there(9))));
    made_there->withdraw_maker(&device);
}

void pictures_in_memory_the_window_made()
{
    gpu::MadePictures& there = *gpu::made_pictures();
    gpu::DeviceIdentity device;
    device.device[2] = 7;
    gpu::DeviceIdentity other = device;
    other.driver[0] = 1;
    std::size_t const before = there.counts().pictures;
    CHECK(!there.image(device, 64, 128)); // nobody makes them
    there.set_maker(&device, device, pretend);
    CHECK(!there.image(other, 64, 128));
    CHECK(!there.image(device, 0, 128));
    CHECK(!there.image(device, 8193, 8192));
    there.withdraw_maker(&other); // not whose it is
    std::shared_ptr<gpu::SharedImage const> image = there.image(device, 64, 128);
    CHECK(image && image->number != 0 && image->plane.width == 64 && image->plane.height == 128);
    if (!image)
        return;
    CHECK_EQ(there.counts().pictures, before + 1);
    CHECK_EQ(there.counts().bytes, std::uint64_t { 64 * 128 * 4 });

    PictureSender sender;
    PictureReader reader(sender.let_go());
    auto const showing = [&](std::shared_ptr<gpu::SharedImage const> shared, int width, int height) {
        auto on = std::make_shared<gpu::raster::OnGpu>();
        on->shared = std::move(shared);
        auto scroll = std::make_shared<ScrollPicture>();
        scroll->bands.emplace_back(0, BandPicture { nullptr, std::make_shared<gpu::raster::DrawnPicture const>(width, height, std::move(on)) });
        return sender.say({ nullptr, std::move(scroll), nullptr });
    };
    // One whose page has let it go before the window reads of it is still there.
    std::uint64_t const number = image->number;
    SaidDrawn const said = showing(std::move(image), 64, 128);
    CHECK_EQ(said.along.size(), 0u);
    SaidDrawn const after = sender.say({});
    static_cast<void>(sender.say({}));
    std::optional<PageDrawn> window = reader.read(said);
    CHECK(window && window->scroll && window->scroll->bands.size() == 1 && window->scroll->bands.front().second.drawn);
    if (!window || !window->scroll || window->scroll->bands.empty() || !window->scroll->bands.front().second.drawn)
        return;
    std::shared_ptr<gpu::raster::OnGpu const> on = window->scroll->bands.front().second.drawn->on_gpu();
    CHECK(on && on->shared && on->shared == there.image_said(number) && on->shared->from == nullptr);
    // The page has its memory back when the window has done with it, and not before.
    CHECK(reader.read(after).has_value());
    window.reset();
    CHECK_EQ(there.counts().pictures, before + 1);
    on.reset();
    CHECK_EQ(there.counts().pictures, before);
    CHECK_EQ(there.counts().bytes, std::uint64_t { 0 });

    // What a page says wrongly of one is refused: its size, a number the
    // window never gave, another kind's.
    std::shared_ptr<gpu::SharedImage const> const small = there.image(device, 32, 32);
    std::shared_ptr<gpu::SharedPlanes const> const planes = there.planes(device, 64, 128);
    CHECK(small && planes);
    if (!small || !planes)
        return;
    CHECK(reader.read(showing(small, 32, 32)).has_value());
    CHECK(!reader.read(showing(small, 64, 128)).has_value());
    for (std::uint64_t const wrong : { std::uint64_t { 0 }, planes->chroma_number + 1, planes->luma_number }) {
        auto claimed = std::make_shared<gpu::SharedImage>();
        claimed->number = wrong;
        claimed->plane = { -1, 1u << 20, 1, 64, 128 };
        CHECK(!reader.read(showing(std::move(claimed), 64, 128)).has_value());
    }
    there.withdraw_maker(&device);
    CHECK(!there.image(device, 64, 128));
}

void memory_is_painted_in_again_only_when_let_go()
{
    PictureSender sender;
    PictureReader reader(sender.let_go());
    auto const showing = [&](std::uint8_t shade) {
        return PageDrawn { std::make_shared<PagePicture const>(painted(sender.pool(), 400, 300, shade)), nullptr, nullptr };
    };
    std::optional<PageDrawn> window = reader.read(sender.say(showing(1)));
    CHECK(window && window->picture);
    std::shared_ptr<Bitmap const> held = window->picture->get();
    std::uint8_t const* const first = held->pixels().data();
    // The page goes on while the window still draws the first.
    window = reader.read(sender.say(showing(2)));
    window = reader.read(sender.say(showing(3)));
    CHECK(window && window->picture && window->picture->get()->pixels().data() != first);
    CHECK_EQ(held->pixel(0, 0).r, 1);
    CHECK_EQ(held->pixel(399, 299).r, 1);
    CHECK_EQ(sender.held(), 2u); // the first, and the one shown
    // Let go, it is the next to be painted in.
    held.reset();
    CHECK_EQ(sender.held(), 1u);
    std::uint64_t const made = sender.pool().counts().made;
    window = reader.read(sender.say(showing(4)));
    window = reader.read(sender.say(showing(5)));
    window = reader.read(sender.say(showing(6)));
    CHECK_EQ(sender.pool().counts().made, made);
    CHECK(sender.pool().counts().again >= 3);
    CHECK(window && window->picture && window->picture->get()->pixel(7, 7).r == 6);
    // A page that is hidden keeps none, nor what the window gives back after.
    CHECK(sender.pool().counts().idle_bytes > 0);
    sender.pool().let_go();
    CHECK_EQ(sender.pool().counts().idle_bytes, 0u);
    window = reader.read(sender.say({}));
    window.reset();
    static_cast<void>(sender.say({}));
    CHECK_EQ(sender.held(), 0u);
    CHECK_EQ(sender.pool().counts().idle_bytes, 0u);
    // The window outlives the page.
    std::shared_ptr<Bitmap const> last;
    {
        PictureSender gone;
        PictureReader its(gone.let_go());
        last = its.read(gone.say({ std::make_shared<PagePicture const>(painted(gone.pool(), 400, 300, 66)), nullptr, nullptr }))->picture->get();
    }
    CHECK_EQ(last->pixel(3, 3).r, 66);
}

void painted_elsewhere_is_copied()
{
    PictureSender sender;
    PictureReader reader(sender.let_go());
    auto plain = std::make_shared<Bitmap>(300, 200, Color::rgb(1, 2, 3));
    std::optional<PageDrawn> const read = reader.read(sender.say({ std::make_shared<PagePicture const>(plain), nullptr, nullptr }));
    CHECK_EQ(sender.counts().copied, 1u);
    CHECK(read && read->picture && same(read->picture->get(), plain));
}

// What a page can come up with is brought within bounds, never refused.
void an_odd_page_is_still_shown()
{
    PictureSender sender;
    PictureReader reader(sender.let_go());
    std::shared_ptr<ScrollPicture> const odd = everything(sender.pool());
    odd->over_rect = { 2147483647, -2147483647 - 1, -5, 2147483647 };
    odd->scrollers[0].max_y = -3;
    odd->scrollers[0].port = { -2147483647 - 1, 0, 2147483647, 3 };
    odd->planes[0].offset_x = std::numeric_limits<double>::infinity();
    odd->frame_ms = std::numeric_limits<double>::quiet_NaN();
    auto far = std::make_shared<PlaneMotion>(*odd->planes[1].motion);
    far->to_page[0][2] = 1e300;
    odd->planes[1].motion = far;
    auto bright = std::make_shared<PlaneMotion>(*odd->planes[0].motion);
    bright->opacity = { 1.25f, -0.5f };
    odd->planes[0].motion = bright;
    std::optional<PageDrawn> const read = reader.read(sender.say(in_parts(odd)));
    CHECK(read && read->scroll);
    CHECK(read && read->scroll && !read->scroll->planes[1].motion);
    CHECK(read && read->scroll && read->scroll->planes[0].motion && read->scroll->planes[0].motion->opacity == (std::vector<float> { 1, 0 }));
    CHECK(read && read->scroll && read->scroll->scrollers[0].max_y == 0);
}

void what_is_not_right_is_refused()
{
    PictureSender sender;
    std::shared_ptr<ScrollPicture const> const scroll = everything(sender.pool());
    SaidDrawn const good = sender.say(in_parts(scroll));
    auto const reads = [](SaidDrawn const& said) { return PictureReader({}).read(said).has_value(); };
    CHECK(reads(good));
    // Cut short anywhere, or run on.
    for (std::size_t size = 0; size < good.bytes.size(); size += 1 + good.bytes.size() / 400) {
        SaidDrawn cut = good;
        cut.bytes.resize(size);
        CHECK(!reads(cut));
    }
    SaidDrawn longer = good;
    longer.bytes.push_back(0);
    CHECK(!reads(longer));
    // A block too few, one too many, one too small for its picture, none.
    SaidDrawn fewer = good;
    fewer.along.pop_back();
    CHECK(!reads(fewer));
    SaidDrawn more = good;
    more.along.push_back(more.along.front());
    CHECK(!reads(more));
    SaidDrawn small = good;
    small.along.front() = platform::SharedBlock::make(4096);
    CHECK(!reads(small));
    SaidDrawn none = good;
    none.along.front() = std::shared_ptr<platform::SharedBlock>();
    CHECK(!reads(none));
    // Any byte changed: another message or none, and it does no harm to put
    // together what was read (the sanitizers watch).
    for (std::size_t at = 0; at < good.bytes.size(); ++at) {
        for (std::uint8_t const value : { std::uint8_t { 0 }, std::uint8_t { 1 }, std::uint8_t { 0x7f }, std::uint8_t { 0xff } }) {
            SaidDrawn changed = good;
            changed.bytes[at] = value;
            std::optional<PageDrawn> const read = PictureReader({}).read(changed);
            if (read && read->picture && read->picture->width() <= 500 && read->picture->height() <= 500 && at % 7 == 0)
                static_cast<void>(read->picture->get());
        }
    }
    // A message that names what only an earlier one brought, to a reader that
    // has not seen that; and the same one twice, whose numbers are used up.
    SaidDrawn const after = sender.say({ nullptr, scroll, nullptr });
    CHECK(!reads(after));
    PictureReader reader({});
    CHECK(reader.read(good).has_value());
    CHECK(!reader.read(good).has_value());
    CHECK(reader.read(after).has_value()); // and the one refused changed nothing
}

void a_block_from_elsewhere()
{
#if defined(__linux__)
    std::shared_ptr<platform::SharedBlock> const made = platform::SharedBlock::make(10000);
    CHECK(made && made->descriptor() >= 0 && made->bytes().size() >= 10000);
    if (!made)
        return;
    made->bytes()[9999] = 42;
    std::shared_ptr<platform::SharedBlock> const taken = platform::SharedBlock::take(dup(made->descriptor()), 10000);
    CHECK(taken && taken->bytes().size() == 10000 && taken->bytes()[9999] == 42);
    made->bytes()[9999] = 43;
    CHECK(taken && taken->bytes()[9999] == 43);
    CHECK(ftruncate(made->descriptor(), 0) != 0); // nobody can take it from under a reader
    CHECK(!platform::SharedBlock::take(dup(made->descriptor()), 1 << 20)); // more than there is
    CHECK(!platform::SharedBlock::take(-1, 1));
    // Memory that can still shrink, and a file, which always can.
    int const loose = memfd_create("loose", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    CHECK(loose >= 0 && ftruncate(loose, 20000) == 0);
    CHECK(!platform::SharedBlock::take(loose, 10000));
    CHECK(!platform::SharedBlock::take(open("/proc/self/exe", O_RDONLY | O_CLOEXEC), 100));
#endif
}

void a_bitmap_on_a_block()
{
    std::shared_ptr<platform::SharedBlock> const block = platform::SharedBlock::make(40 * 30 * 4);
    CHECK(block != nullptr);
    Bitmap on(40, 30, block);
    CHECK(on.block() == block);
    on.fill_rect({ 0, 0, 40, 30 }, Color::rgb(9, 8, 7));
    CHECK_EQ(block->bytes()[0], 9);
    Bitmap copy = on; // its own
    CHECK(!copy.block() && copy.pixels() == on.pixels());
    copy.set_pixel(0, 0, Color::rgb(1, 1, 1));
    CHECK_EQ(on.pixel(0, 0).r, 9);
    copy = on;
    CHECK(copy.pixels() == on.pixels());
    Bitmap moved = std::move(on);
    CHECK(moved.block() == block && moved.pixel(39, 29).b == 7);
    std::vector<std::uint8_t> other(40 * 30 * 4, 5);
    moved.swap_pixels(other);
    CHECK(other[0] == 9 && moved.pixel(1, 1).g == 5);
    Bitmap const too_small(400, 300, block);
    CHECK(!too_small.block() && too_small.pixels().size() == 400u * 300u * 4u);
}


// A page's icon: as it is, smaller when it is very large, none, and nothing
// for bytes that are no icon.
void icons()
{
    Bitmap small(3, 2, Color::rgba(10, 20, 30, 40));
    std::vector<std::uint8_t> const said = said_icon(&small);
    std::optional<std::shared_ptr<Bitmap const>> const read = read_icon(said);
    CHECK(read && *read && (*read)->width() == 3 && (*read)->height() == 2 && (*read)->pixels() == small.pixels());
    for (std::size_t size = 0; size < said.size(); ++size)
        CHECK(!read_icon({ said.begin(), said.begin() + static_cast<std::ptrdiff_t>(size) }));
    std::vector<std::uint8_t> wrong = said;
    wrong[1] = 4; // wider than its pixels
    CHECK(!read_icon(wrong));
    wrong[4] = 0xff; // a width below none
    CHECK(!read_icon(wrong));
    std::optional<std::shared_ptr<Bitmap const>> const none = read_icon(said_icon(nullptr));
    CHECK(none && !*none);
    Bitmap const large(most_icon * 2, 1, Color::rgb(1, 2, 3));
    std::optional<std::shared_ptr<Bitmap const>> const smaller = read_icon(said_icon(&large));
    CHECK(smaller && *smaller && (*smaller)->width() == most_icon && (*smaller)->height() == 1);
}
}

int main()
{
    a_bitmap_on_a_block();
    a_block_from_elsewhere();
    what_is_said_is_what_is_read();
    a_picture_is_sent_once();
    video_frames_go_as_they_were_decoded();
    pictures_in_memory_the_window_made();
    memory_is_painted_in_again_only_when_let_go();
    painted_elsewhere_is_copied();
    an_odd_page_is_still_shown();
    what_is_not_right_is_refused();
    icons();
    return sashfold::test::report("test_page_drawn");
}
