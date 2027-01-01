#include "ui/PageDrawn.h"

#include "core/Wire.h"
#include "gpu/YuvPicture.h"
#include "gpu/raster/DrawnPicture.h"
#include "media/Yuv.h"
#include "paint/Painter.h"
#include "platform/SharedMemory.h"

#include <algorithm>
#include <cmath>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace sashfold::ui {

bool plane_at(PlaneMotion const& motion, double now_ms, std::array<double, 9>& to_page, float& opacity)
{
    std::size_t const count = motion.to_page.size();
    if (count == 0 || count != motion.opacity.size() || !(motion.step_ms > 0))
        return false;
    double at = (now_ms - motion.first_ms) / motion.step_ms;
    if (!std::isfinite(at))
        return false;
    auto const whole = static_cast<double>(count);
    if (motion.repeats) {
        at = std::fmod(at, whole);
        if (at < 0)
            at += whole;
    } else {
        at = std::clamp(at, 0.0, whole - 1);
    }
    std::size_t const first = std::min(count - 1, static_cast<std::size_t>(std::floor(at)));
    std::size_t const second = motion.repeats ? (first + 1) % count : std::min(count - 1, first + 1);
    double const weight = std::clamp(at - std::floor(at), 0.0, 1.0);
    for (std::size_t i = 0; i < 9; ++i)
        to_page[i] = motion.to_page[first][i] + (motion.to_page[second][i] - motion.to_page[first][i]) * weight;
    opacity = motion.opacity[first] + (motion.opacity[second] - motion.opacity[first]) * static_cast<float>(weight);
    return true;
}

std::array<double, 9> planes_joined(std::array<double, 9> const& outer, std::array<double, 9> const& inner)
{
    std::array<double, 9> out {};
    for (std::size_t row = 0; row < 3; ++row)
        for (std::size_t column = 0; column < 3; ++column)
            out[row * 3 + column] = outer[row * 3] * inner[column] + outer[row * 3 + 1] * inner[3 + column] + outer[row * 3 + 2] * inner[6 + column];
    return out;
}

void draw_bar(Bitmap& onto, ShownScroller const& shown, int x, int y, int at)
{
    if (!shown.track.is_empty() && shown.thumb) {
        onto.fill_rect(Rect { shown.track.x + x, shown.track.y + y, shown.track.width, shown.track.height }, paint::bar_track_color());
        onto.draw(*shown.thumb, shown.thumb_now.x + x, shown.thumb_y(at) + y);
    }
    if (!shown.track_across.is_empty() && shown.thumb_across) {
        onto.fill_rect(Rect { shown.track_across.x + x, shown.track_across.y + y, shown.track_across.width, shown.track_across.height },
            paint::bar_track_color());
        onto.draw(*shown.thumb_across, shown.thumb_across_at.x + x, shown.thumb_across_at.y + y);
    }
}

void put_together(Bitmap& whole, ScrollPicture const& parts)
{
    for (auto const& [top, band] : parts.bands) {
        int const y = top - parts.scroll_y;
        if (y < whole.height() && y + band.height() > 0)
            whole.blit(*band.pixels(), 0, y);
    }
    for (ShownScroller const& shown : parts.scrollers) {
        Rect const through = shown.clip.value_or(shown.port);
        whole.set_clip(Rect { through.x, through.y - parts.scroll_y, through.width, through.height });
        for (auto const& [top, band] : shown.bands)
            whole.draw(*band, shown.content_x, shown.port.y - shown.offset_y + top - parts.scroll_y);
        draw_bar(whole, shown, 0, -parts.scroll_y, shown.offset_y);
    }
    for (ShownPlane const& shown : parts.planes) {
        std::array<double, 9> to_page {};
        float opacity = 1;
        if (!shown.picture || !shown.motion || !plane_at(*shown.motion, parts.frame_ms, to_page, opacity))
            continue;
        whole.set_clip(shown.clip ? std::optional<Rect>(Rect { shown.clip->x, shown.clip->y - parts.scroll_y, shown.clip->width, shown.clip->height }) : std::nullopt);
        whole.draw_transformed(*shown.picture,
            planes_joined(plane_moved(0, -static_cast<double>(parts.scroll_y)), planes_joined(to_page, plane_moved(shown.offset_x, shown.offset_y))), opacity);
    }
    whole.set_clip(std::nullopt);
    if (parts.over)
        whole.draw(*parts.over, parts.over_rect.x, parts.over_rect.y);
    if (parts.fixed)
        whole.draw(*parts.fixed, 0, 0);
    if (parts.thumb)
        whole.draw(*parts.thumb, parts.thumb_rect.x, parts.thumb_rect.y);
}

namespace {

// What a message may hold at most, and how far from nothing a number in it
// may be: far past any page, and near enough that the window's sums with
// them cannot run over.
constexpr int farthest = 1 << 28;
constexpr int largest_side = 1 << 16;
constexpr std::size_t most_pictures = 16384;
constexpr std::size_t most_listed = 65536;
constexpr std::size_t most_tiles = 4096;
constexpr std::size_t most_planes = 256;
// How large a picture on the GPU may be said to be, in pixels: the window has
// only the page's word for it, and makes room for that many when it reads one
// back. (An 8192 x 8192 picture.)
constexpr std::int64_t most_pixels_on_gpu = std::int64_t { 1 } << 26;
bool too_large_on_gpu(int width, int height) { return static_cast<std::int64_t>(width) * height > most_pixels_on_gpu; }
constexpr double farthest_moved = 1e9;

// How a picture that the window has not seen comes.
enum class Comes : std::uint8_t {
    InBytes, // in the message itself
    InBlock, // the next of what is sent along, a block
    OnGpu, // the same, drawn on the window's own GPU
    Decoded, // a video's frame as it was decoded: any of these ways, or on the GPU (NewPicture::frame)
    HandedOver, // the same, drawn on a device of the page's own (NewPicture::memory)
};

// The memory on the GPU that a picture handed over is in.
struct SaidMemory {
    gpu::DeviceIdentity device;
    std::uint64_t size = 0;
    std::uint32_t type = 0;
    template<typename Wire> void fields(Wire& wire) { wire(device.device, device.driver, size, type); }
};

// A video's frame: luma, and after it the color differences at half the size.
struct SaidFrame {
    std::uint64_t planes = 0; // the number of the planes on the GPU it is in; 0: its bytes are in a block, or said
    int crop_x = 0;
    int crop_y = 0;
    media::YuvMatrix matrix = media::YuvMatrix::Bt709;
    bool full_range = false;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(planes, crop_x, crop_y);
        wire.word(matrix, media::YuvMatrix::Identity);
        wire(full_range);
    }
};

// Planes a decoder leaves its frames in, and will again.
struct NewPlanes {
    std::uint64_t number = 0;
    SaidMemory luma;
    int width = 0;
    int height = 0;
    SaidMemory chroma;
    int chroma_width = 0;
    int chroma_height = 0;
    template<typename Wire> void fields(Wire& wire) { wire(number, luma, width, height, chroma, chroma_width, chroma_height); }
};

struct NewPicture {
    std::uint64_t number = 0;
    Comes comes = Comes::InBytes;
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> bytes;
    std::optional<SaidMemory> memory;
    std::optional<SaidFrame> frame;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(number);
        wire.word(comes, Comes::HandedOver);
        wire(width, height, bytes, memory, frame);
    }
};

struct NewMotion {
    std::uint64_t number = 0;
    double first_ms = 0;
    double step_ms = 0;
    bool repeats = false;
    std::vector<std::array<double, 9>> to_page;
    std::vector<float> opacity;
    template<typename Wire> void fields(Wire& wire) { wire(number, first_ms, step_ms, repeats, to_page, opacity); }
};

// (A number of 0 is no picture.)
struct SaidBand {
    int top = 0;
    std::uint64_t picture = 0;
    template<typename Wire> void fields(Wire& wire) { wire(top, picture); }
};

struct SaidPlane {
    std::uint64_t picture = 0;
    std::uint64_t motion = 0;
    double offset_x = 0;
    double offset_y = 0;
    std::optional<Rect> clip;
    template<typename Wire> void fields(Wire& wire) { wire(picture, motion, offset_x, offset_y, clip); }
};

struct SaidScroller {
    std::uint64_t key = 0;
    Rect port;
    std::optional<Rect> clip;
    int content_x = 0;
    int offset_y = 0;
    int max_y = 0;
    int offset_x = 0;
    int max_x = 0;
    bool holds_push = false;
    std::vector<SaidBand> bands;
    Rect track;
    std::uint64_t thumb = 0;
    Rect thumb_now;
    int thumb_first_y = 0;
    int thumb_last_y = 0;
    Rect track_across;
    std::uint64_t thumb_across = 0;
    Rect thumb_across_at;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(key, port, clip, content_x, offset_y, max_y, offset_x, max_x, holds_push, bands);
        wire(track, thumb, thumb_now, thumb_first_y, thumb_last_y, track_across, thumb_across, thumb_across_at);
    }
};

struct SaidScroll {
    std::vector<SaidBand> bands;
    std::uint64_t fixed = 0;
    std::uint64_t over = 0;
    Rect over_rect;
    std::uint64_t thumb = 0;
    Rect thumb_rect;
    std::vector<SaidPlane> planes;
    double frame_ms = 0;
    std::vector<SaidScroller> scrollers;
    bool in_parts = false;
    bool view_alone = false;
    int origin_y = 0;
    int scroll_y = 0;
    int max_scroll = 0;
    std::uint64_t wheels_applied = 0;
    std::vector<Rect> wheel_regions;
    bool wheel_everywhere = false;
    int page_foot = 0;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(bands, fixed, over, over_rect, thumb, thumb_rect, planes, frame_ms, scrollers, in_parts, view_alone);
        wire(origin_y, scroll_y, max_scroll, wheels_applied, wheel_regions, wheel_everywhere, page_foot);
    }
};

struct SaidSpan {
    int at = 0;
    int size = 0;
    template<typename Wire> void fields(Wire& wire) { wire(at, size); }
};

struct SaidPlacement {
    std::uint64_t under = 0;
    bool see_through = false;
    std::vector<SaidSpan> across;
    std::vector<SaidSpan> down;
    std::optional<std::array<double, 9>> transform;
    template<typename Wire> void fields(Wire& wire) { wire(under, see_through, across, down, transform); }
};

struct SaidPatch {
    Rect rect;
    std::uint64_t bitmap = 0;
    std::uint64_t frame = 0;
    Rect drawn;
    std::uint64_t decoded = 0;
    std::optional<SaidPlacement> placed;
    template<typename Wire> void fields(Wire& wire) { wire(rect, bitmap, frame, drawn, decoded, placed); }
};

enum class Whole : std::uint8_t {
    None, // nothing to show
    Painted, // one picture
    InParts, // what the scroll picture is made of, laid together
};

enum class Scroll : std::uint8_t { None, AsBefore, New };

struct Message {
    std::vector<NewPlanes> planes;
    std::vector<std::uint64_t> planes_gone; // the decoder has let them go: no frame is in them again
    std::vector<NewPicture> pictures;
    std::vector<NewMotion> motions;
    Scroll scroll_is = Scroll::None;
    std::optional<SaidScroll> scroll;
    Whole whole = Whole::None;
    std::uint64_t painted = 0;
    int width = 0;
    int height = 0;
    Color background;
    std::optional<std::vector<SaidPatch>> patches;
    template<typename Wire> void fields(Wire& wire)
    {
        wire(planes, planes_gone, pictures, motions);
        wire.word(scroll_is, Scroll::New);
        wire(scroll);
        wire.word(whole, Whole::InParts);
        wire(painted, width, height, background, patches);
    }
};

std::size_t frame_luma_bytes(int width, int height) { return static_cast<std::size_t>(width) * static_cast<std::size_t>(height); }
std::size_t frame_bytes(int width, int height)
{
    return frame_luma_bytes(width, height) + static_cast<std::size_t>((width + 1) / 2) * static_cast<std::size_t>((height + 1) / 2) * 2u;
}

// What the page's own numbers are made before they are said, so that no page,
// however odd, says what the reader refuses.
int told(int value) { return std::clamp(value, -farthest, farthest); }
double told(double value) { return std::isfinite(value) ? std::clamp(value, -farthest_moved, farthest_moved) : 0; }
Rect told(Rect const& rect) { return { told(rect.x), told(rect.y), std::clamp(rect.width, 0, farthest), std::clamp(rect.height, 0, farthest) }; }
std::optional<Rect> told(std::optional<Rect> const& rect) { return rect ? std::optional<Rect>(told(*rect)) : std::nullopt; }

}

// ---------------------------------------------------------------- the page's

namespace {

bool sane(int value) { return value >= -farthest && value <= farthest; }
bool sane(Rect const& rect) { return sane(rect.x) && sane(rect.y) && rect.width >= 0 && rect.width <= farthest && rect.height >= 0 && rect.height <= farthest; }
bool sane(std::optional<Rect> const& rect) { return !rect || sane(*rect); }
bool sane(double value) { return std::isfinite(value) && std::abs(value) <= farthest_moved; }
bool sane(std::array<double, 9> const& matrix) { return std::ranges::all_of(matrix, [](double value) { return sane(value); }); }

}

struct PictureSender::Held {
    std::mutex mutex;
    // What lies in blocks, or is lent by a decoder, and the window may still
    // draw, by number.
    std::unordered_map<std::uint64_t, std::shared_ptr<void const>> blocks;
};

// What one message names, kept until the next has been made: for as long as a
// picture is held here its address is its own, and its number stands.
struct PictureSender::Named {
    std::unordered_map<void const*, std::pair<std::uint64_t, std::shared_ptr<void const>>> things;
};

PictureSender::PictureSender()
    : m_held(std::make_shared<Held>())
    , m_scroll_named(std::make_unique<Named>())
    , m_page_named(std::make_unique<Named>())
{
}

PictureSender::~PictureSender() = default;

std::function<void(std::uint64_t)> PictureSender::let_go() const
{
    return [weak = std::weak_ptr<Held>(m_held)](std::uint64_t number) {
        std::shared_ptr<Held> const held = weak.lock();
        if (!held)
            return;
        std::shared_ptr<void const> gone; // let go past the lock
        std::lock_guard const lock(held->mutex);
        if (auto const found = held->blocks.find(number); found != held->blocks.end()) {
            gone = std::move(found->second);
            held->blocks.erase(found);
        }
    };
}

std::size_t PictureSender::held() const
{
    std::lock_guard const lock(m_held->mutex);
    return m_held->blocks.size();
}

SaidDrawn PictureSender::say(PageDrawn const& now)
{
    SaidDrawn out;
    Message message;
    auto scroll_named = std::make_unique<Named>();
    auto page_named = std::make_unique<Named>();
    Named* naming = scroll_named.get();
    bool const same_scroll = now.scroll && now.scroll == m_scroll;

    // The number of a thing the message names: the one it had in the last
    // message, or a new one, and then `is_new` says it.
    auto const number_of = [&](std::shared_ptr<void const> const& thing, auto const& is_new) -> std::uint64_t {
        if (!thing)
            return 0;
        for (Named const* const names : { static_cast<Named const*>(scroll_named.get()), static_cast<Named const*>(page_named.get()),
                 static_cast<Named const*>(m_scroll_named.get()), static_cast<Named const*>(m_page_named.get()) }) {
            if (auto const found = names->things.find(thing.get()); found != names->things.end()) {
                std::pair<std::uint64_t, std::shared_ptr<void const>> const known = found->second;
                naming->things.insert_or_assign(thing.get(), known);
                return known.first;
            }
        }
        std::uint64_t const number = ++m_last_number;
        naming->things.insert_or_assign(thing.get(), std::pair(number, thing));
        is_new(number);
        return number;
    };
    auto const picture = [&](std::shared_ptr<Bitmap const> const& bitmap) -> std::uint64_t {
        if (bitmap && (bitmap->width() > largest_side || bitmap->height() > largest_side))
            return 0; // no window shows one
        return number_of(bitmap, [&](std::uint64_t number) {
            NewPicture one;
            one.number = number;
            one.width = bitmap->width();
            one.height = bitmap->height();
            PixelView const pixels = bitmap->pixels();
            std::shared_ptr<Bitmap const> in_block = bitmap;
            auto lent = std::dynamic_pointer_cast<LentBlock>(bitmap->block());
            if (!lent && pixels.size() > small_picture_bytes) {
                // Painted in ordinary memory: a copy is sent.
                std::shared_ptr<Bitmap> const copy = m_pool.unpainted(one.width, one.height);
                std::ranges::copy(pixels, copy->writable_pixels().begin());
                lent = std::dynamic_pointer_cast<LentBlock>(copy->block());
                in_block = copy;
                ++m_counts.copied;
            }
            if (lent) {
                one.comes = Comes::InBlock;
                out.along.emplace_back(lent->shared());
                std::lock_guard const lock(m_held->mutex);
                m_held->blocks.emplace(number, std::move(in_block));
            } else {
                one.bytes.assign(pixels.begin(), pixels.end());
            }
            ++m_counts.sent;
            message.pictures.push_back(std::move(one));
        });
    };
    auto const on_gpu = [&](std::shared_ptr<gpu::raster::DrawnPicture const> const& drawn) -> std::uint64_t {
        if (drawn && too_large_on_gpu(drawn->width(), drawn->height()))
            return picture(drawn->software());
        return number_of(drawn, [&](std::uint64_t number) {
            if (std::shared_ptr<gpu::SharedImage const> const shared = drawn->on_gpu() ? drawn->on_gpu()->shared : nullptr) {
                message.pictures.push_back({ number, Comes::HandedOver, drawn->width(), drawn->height(), {},
                    SaidMemory { shared->device, shared->plane.allocation_size, shared->plane.memory_type }, {} });
                out.along.emplace_back(shared);
            } else {
                message.pictures.push_back({ number, Comes::OnGpu, drawn->width(), drawn->height(), {}, {}, {} });
                out.along.emplace_back(drawn);
            }
            ++m_counts.sent;
        });
    };
    // (Found again, or new: said before the pictures.)
    std::vector<SentAlong> planes_along;
    auto const planes_of = [&](std::shared_ptr<gpu::SharedPlanes const> const& planes) {
        for (Planes const& known : m_planes) {
            if (known.planes.lock() == planes)
                return known.number;
        }
        m_planes.push_back({ planes, ++m_last_planes });
        auto const memory = [&](gpu::SharedPlanes::Plane const& plane) { return SaidMemory { planes->device, plane.allocation_size, plane.memory_type }; };
        message.planes.push_back({ m_last_planes, memory(planes->luma), planes->luma.width, planes->luma.height, memory(planes->chroma),
            planes->chroma.width, planes->chroma.height });
        planes_along.emplace_back(planes);
        return m_last_planes;
    };
    auto const decoded = [&](std::shared_ptr<gpu::YuvPicture const> const& frame) -> std::uint64_t {
        // (A decoder makes no other.)
        if (!frame || frame->width <= 0 || frame->height <= 0 || frame->width > largest_side || frame->height > largest_side
            || frame->chroma_width != (frame->width + 1) / 2 || frame->chroma_height != (frame->height + 1) / 2
            || frame->matrix > static_cast<std::uint8_t>(media::YuvMatrix::Identity) || (frame->on_gpu ? too_large_on_gpu(frame->width, frame->height) : !frame->have_planes()))
            return 0;
        return number_of(frame, [&](std::uint64_t number) {
            NewPicture one;
            one.number = number;
            one.comes = Comes::Decoded;
            one.width = frame->width;
            one.height = frame->height;
            SaidFrame& said = one.frame.emplace();
            said.matrix = static_cast<media::YuvMatrix>(frame->matrix);
            said.full_range = frame->full_range;
            if (frame->on_gpu) {
                said.planes = planes_of(frame->on_gpu);
                said.crop_x = frame->crop_x;
                said.crop_y = frame->crop_y;
                std::lock_guard const lock(m_held->mutex);
                m_held->blocks.emplace(number, frame);
            } else {
                std::span<std::uint8_t const> const luma = frame->luma_bytes().first(frame_luma_bytes(one.width, one.height));
                std::span<std::uint8_t const> const chroma = frame->chroma_bytes().first(frame_bytes(one.width, one.height) - luma.size());
                if (std::shared_ptr<LentBlock> const block = m_pool.block(luma.size() + chroma.size())) {
                    std::ranges::copy(luma, block->bytes().begin());
                    std::ranges::copy(chroma, block->bytes().begin() + static_cast<std::ptrdiff_t>(luma.size()));
                    out.along.emplace_back(block->shared());
                    ++m_counts.copied;
                    std::lock_guard const lock(m_held->mutex);
                    m_held->blocks.emplace(number, block);
                } else {
                    one.bytes.assign(luma.begin(), luma.end());
                    one.bytes.insert(one.bytes.end(), chroma.begin(), chroma.end());
                }
            }
            ++m_counts.sent;
            message.pictures.push_back(std::move(one));
        });
    };
    auto const motion = [&](std::shared_ptr<PlaneMotion const> const& moves) -> std::uint64_t {
        // (A box thrown past all bounds is not seen.)
        if (moves && (moves->to_page.size() > most_listed || moves->to_page.size() != moves->opacity.size() || !std::isfinite(moves->first_ms)
                || !std::isfinite(moves->step_ms) || !std::ranges::all_of(moves->to_page, [](auto const& matrix) { return sane(matrix); })))
            return 0;
        return number_of(moves, [&](std::uint64_t number) {
            NewMotion& one = message.motions.emplace_back(NewMotion { number, moves->first_ms, moves->step_ms, moves->repeats, moves->to_page, moves->opacity });
            for (float& opacity : one.opacity)
                opacity = std::isfinite(opacity) ? std::clamp(opacity, 0.0f, 1.0f) : 1;
        });
    };

    if (same_scroll) {
        message.scroll_is = Scroll::AsBefore;
    } else if (now.scroll) {
        ScrollPicture const& is = *now.scroll;
        message.scroll_is = Scroll::New;
        SaidScroll& said = message.scroll.emplace();
        for (auto const& [top, band] : is.bands)
            said.bands.push_back({ told(top), band.bitmap ? picture(band.bitmap) : on_gpu(band.drawn) });
        said.fixed = picture(is.fixed);
        said.over = picture(is.over);
        said.over_rect = told(is.over_rect);
        said.thumb = picture(is.thumb);
        said.thumb_rect = told(is.thumb_rect);
        for (ShownPlane const& plane : is.planes)
            said.planes.push_back({ picture(plane.picture), motion(plane.motion), told(plane.offset_x), told(plane.offset_y), told(plane.clip) });
        said.frame_ms = std::isfinite(is.frame_ms) ? is.frame_ms : 0;
        for (ShownScroller const& scroller : is.scrollers) {
            SaidScroller one;
            one.key = scroller.key;
            one.port = told(scroller.port);
            one.clip = told(scroller.clip);
            one.content_x = told(scroller.content_x);
            one.max_y = std::max(told(scroller.max_y), 0);
            one.offset_y = told(scroller.offset_y);
            one.offset_x = told(scroller.offset_x);
            one.max_x = told(scroller.max_x);
            one.holds_push = scroller.holds_push;
            for (auto const& [top, band] : scroller.bands)
                one.bands.push_back({ told(top), picture(band) });
            one.track = told(scroller.track);
            one.thumb = picture(scroller.thumb);
            one.thumb_now = told(scroller.thumb_now);
            one.thumb_first_y = told(scroller.thumb_first_y);
            one.thumb_last_y = told(scroller.thumb_last_y);
            one.track_across = told(scroller.track_across);
            one.thumb_across = picture(scroller.thumb_across);
            one.thumb_across_at = told(scroller.thumb_across_at);
            said.scrollers.push_back(std::move(one));
        }
        said.in_parts = is.in_parts;
        said.view_alone = is.view_alone;
        said.origin_y = told(is.origin_y);
        said.scroll_y = told(is.scroll_y);
        said.max_scroll = told(is.max_scroll);
        said.wheels_applied = is.wheels_applied;
        for (Rect const& region : is.wheel_regions)
            said.wheel_regions.push_back(told(region));
        said.wheel_everywhere = is.wheel_everywhere;
        said.page_foot = is.page_foot;
    }

    naming = page_named.get();
    if (now.picture) {
        if (now.picture->parts() && now.picture->parts() == now.scroll) {
            message.whole = Whole::InParts;
            message.width = now.picture->width();
            message.height = now.picture->height();
            message.background = now.picture->background();
        } else {
            message.whole = Whole::Painted;
            message.painted = picture(now.picture->get());
        }
    }
    if (now.patches) {
        std::vector<SaidPatch>& patches = message.patches.emplace();
        for (PicturePatch const& patch : *now.patches) {
            SaidPatch one;
            one.rect = told(patch.rect);
            one.bitmap = picture(patch.bitmap);
            one.frame = picture(patch.frame);
            one.drawn = told(patch.drawn);
            one.decoded = decoded(patch.decoded);
            if (patch.placed) {
                SaidPlacement& placed = one.placed.emplace();
                placed.under = picture(patch.placed->under);
                placed.see_through = patch.placed->see_through;
                if (patch.placed->across.size() * patch.placed->down.size() <= most_tiles) {
                    for (paint::Placement::Span const& span : patch.placed->across)
                        placed.across.push_back({ told(span.at), std::clamp(span.size, 0, farthest) });
                    for (paint::Placement::Span const& span : patch.placed->down)
                        placed.down.push_back({ told(span.at), std::clamp(span.size, 0, farthest) });
                }
                if (patch.placed->transform && sane(*patch.placed->transform))
                    placed.transform = patch.placed->transform;
            }
            patches.push_back(std::move(one));
        }
    }

    // (What the scroll picture named stays named for as long as it is shown.)
    if (!same_scroll) {
        m_scroll_named = std::move(scroll_named);
        m_scroll = now.scroll;
    }
    m_page_named = std::move(page_named);
    std::erase_if(m_planes, [&](Planes const& known) {
        if (!known.planes.expired())
            return false;
        message.planes_gone.push_back(known.number);
        return true;
    });
    out.along.insert(out.along.begin(), planes_along.begin(), planes_along.end());
    WireWriter writer;
    writer(message);
    out.bytes = writer.take();
    ++m_counts.messages;
    m_counts.bytes += out.bytes.size();
    return out;
}

// -------------------------------------------------------------- the window's

namespace {

// Held with a video's frame left on the GPU: the page hears when it goes, and
// its decoder may write into the planes again.
class Lease {
public:
    Lease(std::uint64_t number, std::function<void(std::uint64_t)> let_go)
        : m_number(number)
        , m_let_go(std::move(let_go))
    {
    }
    Lease(Lease const&) = delete;
    Lease& operator=(Lease const&) = delete;
    ~Lease()
    {
        if (m_let_go)
            m_let_go(m_number);
    }

private:
    std::uint64_t m_number;
    std::function<void(std::uint64_t)> m_let_go;
};

// A block as the window draws from it: the page hears when it no longer does.
class TakenBlock final : public PixelBlock {
public:
    TakenBlock(std::shared_ptr<platform::SharedBlock> block, std::uint64_t number, std::function<void(std::uint64_t)> let_go)
        : m_block(std::move(block))
        , m_number(number)
        , m_let_go(std::move(let_go))
    {
    }
    ~TakenBlock() override
    {
        m_block.reset();
        if (m_let_go)
            m_let_go(m_number);
    }
    std::span<std::uint8_t> bytes() override { return m_block->bytes(); }

private:
    std::shared_ptr<platform::SharedBlock> m_block;
    std::uint64_t m_number;
    std::function<void(std::uint64_t)> m_let_go;
};

}

struct PictureReader::Known {
    std::unordered_map<std::uint64_t, std::shared_ptr<Bitmap const>> bitmaps;
    std::unordered_map<std::uint64_t, std::shared_ptr<gpu::raster::DrawnPicture const>> drawn;
    std::unordered_map<std::uint64_t, std::shared_ptr<gpu::YuvPicture const>> decoded;
    std::unordered_map<std::uint64_t, std::shared_ptr<PlaneMotion const>> motions;

    bool has(std::uint64_t number) const
    {
        return bitmaps.contains(number) || drawn.contains(number) || decoded.contains(number) || motions.contains(number);
    }
};

PictureReader::PictureReader(std::function<void(std::uint64_t)> let_go)
    : m_let_go(std::move(let_go))
    , m_scroll_known(std::make_unique<Known>())
    , m_page_known(std::make_unique<Known>())
{
}

PictureReader::~PictureReader() = default;

std::optional<PageDrawn> PictureReader::read(SaidDrawn const& said)
{
    Message message;
    WireReader reader(said.bytes.data(), said.bytes.size());
    reader(message);
    if (!reader.whole())
        return std::nullopt;
    if (message.pictures.size() > most_pictures || message.motions.size() > most_pictures
        || message.scroll.has_value() != (message.scroll_is == Scroll::New) || (message.scroll_is == Scroll::AsBefore && !m_scroll))
        return std::nullopt;

    // What the message brings.
    Known fresh;
    std::size_t next = 0;
    std::unordered_map<std::uint64_t, std::shared_ptr<gpu::SharedPlanes const>> planes = m_planes;
    std::uint64_t last_planes = m_last_planes;
    if (message.planes.size() > most_planes || message.planes_gone.size() > most_planes)
        return std::nullopt;
    for (NewPlanes const& one : message.planes) {
        auto const* const along = next < said.along.size() ? std::get_if<std::shared_ptr<gpu::SharedPlanes const>>(&said.along[next++]) : nullptr;
        auto const fits = [](int width, int height, std::uint64_t pixel, SaidMemory const& memory) {
            return width > 0 && height > 0 && width <= largest_side && height <= largest_side
                && memory.size >= static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * pixel;
        };
        if (!along || !*along || one.number <= last_planes || !(one.luma.device == one.chroma.device) || !fits(one.width, one.height, 1, one.luma)
            || !fits(one.chroma_width, one.chroma_height, 2, one.chroma))
            return std::nullopt;
        last_planes = one.number;
        auto taken = std::make_shared<gpu::SharedPlanes>();
        taken->device = one.luma.device;
        taken->luma = { gpu::duplicate_descriptor((*along)->luma.descriptor), one.luma.size, one.luma.type, one.width, one.height };
        taken->chroma = { gpu::duplicate_descriptor((*along)->chroma.descriptor), one.chroma.size, one.chroma.type, one.chroma_width, one.chroma_height };
        planes.emplace(one.number, std::move(taken));
    }
    if (planes.size() > most_planes)
        return std::nullopt;
    std::unordered_set<std::uint64_t> numbers;
    for (NewPicture& one : message.pictures) {
        // (A number is given once, and they only go up: one that is let go
        // can never be taken for another.)
        if (one.number <= m_last_number || !numbers.insert(one.number).second || one.width < 0 || one.height < 0 || one.width > largest_side
            || one.height > largest_side)
            return std::nullopt;
        std::size_t const size = static_cast<std::size_t>(one.width) * static_cast<std::size_t>(one.height) * 4u;
        if (one.memory.has_value() != (one.comes == Comes::HandedOver) || one.frame.has_value() != (one.comes == Comes::Decoded))
            return std::nullopt;
        if (one.comes == Comes::Decoded) {
            SaidFrame const& is = *one.frame;
            if (one.width == 0 || one.height == 0)
                return std::nullopt;
            auto frame = std::make_shared<gpu::YuvPicture>();
            frame->width = one.width;
            frame->height = one.height;
            frame->chroma_width = (one.width + 1) / 2;
            frame->chroma_height = (one.height + 1) / 2;
            media::set_colors(*frame, { is.matrix, is.full_range });
            if (is.planes != 0) {
                auto const in = planes.find(is.planes);
                if (!one.bytes.empty() || in == planes.end() || too_large_on_gpu(one.width, one.height) || too_large_on_gpu(in->second->luma.width, in->second->luma.height) || is.crop_x < 0 || is.crop_y < 0 || is.crop_x > in->second->luma.width - one.width
                    || is.crop_y > in->second->luma.height - one.height || is.crop_x / 2 > in->second->chroma.width - frame->chroma_width
                    || is.crop_y / 2 > in->second->chroma.height - frame->chroma_height)
                    return std::nullopt;
                frame->on_gpu = in->second;
                frame->crop_x = is.crop_x;
                frame->crop_y = is.crop_y;
                frame->fetch = [](gpu::YuvPicture const& wanted, std::vector<std::uint8_t>& luma, std::vector<std::uint8_t>& chroma) {
                    std::shared_ptr<gpu::raster::PixelFetcher> const fetcher = gpu::raster::pixel_fetcher();
                    return fetcher && wanted.on_gpu && fetcher->fetch(*wanted.on_gpu, wanted, luma, chroma);
                };
                frame->lease = std::make_shared<Lease>(one.number, m_let_go);
            } else if (is.crop_x != 0 || is.crop_y != 0) {
                return std::nullopt;
            } else if (std::size_t const all = frame_bytes(one.width, one.height); !one.bytes.empty()) {
                if (one.bytes.size() != all)
                    return std::nullopt;
                auto const luma_end = one.bytes.begin() + static_cast<std::ptrdiff_t>(frame_luma_bytes(one.width, one.height));
                frame->luma.assign(one.bytes.begin(), luma_end);
                frame->chroma.assign(luma_end, one.bytes.end());
            } else {
                auto const* const block = next < said.along.size() ? std::get_if<std::shared_ptr<platform::SharedBlock>>(&said.along[next++]) : nullptr;
                if (!block || !*block || (*block)->bytes().size() < all)
                    return std::nullopt;
                frame->block = std::make_shared<TakenBlock>(*block, one.number, m_let_go);
            }
            fresh.decoded.emplace(one.number, std::move(frame));
            continue;
        }
        if (one.comes == Comes::InBytes) {
            if (one.bytes.size() != size)
                return std::nullopt;
            fresh.bitmaps.emplace(one.number, std::make_shared<Bitmap const>(one.width, one.height, std::move(one.bytes)));
            continue;
        }
        if (!one.bytes.empty() || next >= said.along.size())
            return std::nullopt;
        SentAlong const& along = said.along[next++];
        if (one.comes == Comes::InBlock) {
            auto const* const block = std::get_if<std::shared_ptr<platform::SharedBlock>>(&along);
            if (!block || !*block || size == 0 || (*block)->bytes().size() < size)
                return std::nullopt;
            fresh.bitmaps.emplace(one.number,
                std::make_shared<Bitmap const>(one.width, one.height, std::make_shared<TakenBlock>(*block, one.number, m_let_go)));
        } else if (one.comes == Comes::OnGpu) {
            auto const* const drawn = std::get_if<std::shared_ptr<gpu::raster::DrawnPicture const>>(&along);
            if (!drawn || !*drawn || (*drawn)->width() != one.width || (*drawn)->height() != one.height)
                return std::nullopt;
            fresh.drawn.emplace(one.number, *drawn);
        } else {
            auto const* const memory = std::get_if<std::shared_ptr<gpu::SharedImage const>>(&along);
            if (!memory || !*memory || size == 0 || too_large_on_gpu(one.width, one.height) || one.memory->size < size)
                return std::nullopt;
            // Made of what was said, and the descriptor: whether the two fit
            // is for the GPU's compositor to see (vulkan::take_over).
            auto shared = std::make_shared<gpu::SharedImage>();
            shared->device = one.memory->device;
            shared->plane = { gpu::duplicate_descriptor((*memory)->plane.descriptor), one.memory->size, one.memory->type, one.width, one.height };
            auto there = std::make_shared<gpu::raster::OnGpu>();
            there->shared = std::move(shared);
            fresh.drawn.emplace(one.number, std::make_shared<gpu::raster::DrawnPicture const>(one.width, one.height, std::move(there)));
        }
    }
    if (next != said.along.size())
        return std::nullopt;
    for (NewMotion& one : message.motions) {
        if (one.number <= m_last_number || !numbers.insert(one.number).second || one.to_page.size() != one.opacity.size() || one.to_page.size() > most_listed
            || !std::isfinite(one.first_ms) || !std::isfinite(one.step_ms) || !std::ranges::all_of(one.to_page, [](auto const& matrix) { return sane(matrix); })
            || !std::ranges::all_of(one.opacity, [](float value) { return value >= 0 && value <= 1; }))
            return std::nullopt;
        auto motion = std::make_shared<PlaneMotion>();
        motion->first_ms = one.first_ms;
        motion->step_ms = one.step_ms;
        motion->repeats = one.repeats;
        motion->to_page = std::move(one.to_page);
        motion->opacity = std::move(one.opacity);
        fresh.motions.emplace(one.number, std::move(motion));
    }

    // What it names: of those, or of what the last message named.
    auto scroll_known = std::make_unique<Known>();
    auto page_known = std::make_unique<Known>();
    Known* knowing = scroll_known.get();
    bool good = true;
    auto const named = [&](std::uint64_t number, auto Known::* kind) {
        typename std::remove_reference_t<decltype(fresh.*kind)>::mapped_type found;
        if (number == 0)
            return found;
        for (Known const* const among : { static_cast<Known const*>(&fresh), static_cast<Known const*>(m_scroll_known.get()),
                 static_cast<Known const*>(m_page_known.get()) }) {
            if (auto const at = (among->*kind).find(number); at != (among->*kind).end()) {
                found = at->second;
                (knowing->*kind).emplace(number, found);
                return found;
            }
        }
        good = false;
        return found;
    };

    PageDrawn now;
    if (message.scroll_is == Scroll::AsBefore) {
        now.scroll = m_scroll;
    } else if (message.scroll) {
        SaidScroll const& is = *message.scroll;
        if (is.bands.size() > most_listed || is.planes.size() > most_listed || is.scrollers.size() > most_listed || is.wheel_regions.size() > most_listed)
            return std::nullopt;
        auto scroll = std::make_shared<ScrollPicture>();
        for (SaidBand const& band : is.bands) {
            BandPicture one;
            if (fresh.drawn.contains(band.picture) || m_scroll_known->drawn.contains(band.picture))
                one.drawn = named(band.picture, &Known::drawn);
            else
                one.bitmap = named(band.picture, &Known::bitmaps);
            good = good && sane(band.top) && (one.drawn || one.bitmap);
            scroll->bands.emplace_back(band.top, std::move(one));
        }
        scroll->fixed = named(is.fixed, &Known::bitmaps);
        scroll->over = named(is.over, &Known::bitmaps);
        scroll->over_rect = is.over_rect;
        scroll->thumb = named(is.thumb, &Known::bitmaps);
        scroll->thumb_rect = is.thumb_rect;
        good = good && sane(is.over_rect) && sane(is.thumb_rect) && std::isfinite(is.frame_ms);
        for (SaidPlane const& plane : is.planes) {
            good = good && sane(plane.offset_x) && sane(plane.offset_y) && sane(plane.clip);
            scroll->planes.push_back({ named(plane.picture, &Known::bitmaps), plane.offset_x, plane.offset_y, named(plane.motion, &Known::motions), plane.clip });
        }
        scroll->frame_ms = is.frame_ms;
        std::size_t inner_bands = 0;
        for (SaidScroller const& scroller : is.scrollers) {
            good = good && sane(scroller.port) && sane(scroller.clip) && sane(scroller.content_x) && sane(scroller.offset_y) && sane(scroller.max_y)
                && scroller.max_y >= 0 && sane(scroller.offset_x) && sane(scroller.max_x) && sane(scroller.track) && sane(scroller.thumb_now)
                && sane(scroller.thumb_first_y) && sane(scroller.thumb_last_y) && sane(scroller.track_across) && sane(scroller.thumb_across_at);
            inner_bands += scroller.bands.size();
            if (!good || inner_bands > most_listed)
                return std::nullopt;
            ShownScroller one;
            one.key = scroller.key;
            one.port = scroller.port;
            one.clip = scroller.clip;
            one.content_x = scroller.content_x;
            one.offset_y = scroller.offset_y;
            one.max_y = scroller.max_y;
            one.offset_x = scroller.offset_x;
            one.max_x = scroller.max_x;
            one.holds_push = scroller.holds_push;
            for (SaidBand const& band : scroller.bands) {
                std::shared_ptr<Bitmap const> picture = named(band.picture, &Known::bitmaps);
                good = good && sane(band.top) && picture;
                one.bands.emplace_back(band.top, std::move(picture));
            }
            one.track = scroller.track;
            one.thumb = named(scroller.thumb, &Known::bitmaps);
            one.thumb_now = scroller.thumb_now;
            one.thumb_first_y = scroller.thumb_first_y;
            one.thumb_last_y = scroller.thumb_last_y;
            one.track_across = scroller.track_across;
            one.thumb_across = named(scroller.thumb_across, &Known::bitmaps);
            one.thumb_across_at = scroller.thumb_across_at;
            scroll->scrollers.push_back(std::move(one));
        }
        good = good && sane(is.origin_y) && sane(is.scroll_y) && sane(is.max_scroll)
            && std::ranges::all_of(is.wheel_regions, [](Rect const& region) { return sane(region); });
        scroll->in_parts = is.in_parts;
        scroll->view_alone = is.view_alone;
        scroll->origin_y = is.origin_y;
        scroll->scroll_y = is.scroll_y;
        scroll->max_scroll = is.max_scroll;
        scroll->wheels_applied = is.wheels_applied;
        scroll->wheel_regions = is.wheel_regions;
        scroll->wheel_everywhere = is.wheel_everywhere;
        scroll->page_foot = is.page_foot;
        now.scroll = std::move(scroll);
    }

    knowing = page_known.get();
    if (message.whole == Whole::Painted) {
        std::shared_ptr<Bitmap const> painted = named(message.painted, &Known::bitmaps);
        if (!painted)
            return std::nullopt;
        now.picture = std::make_shared<PagePicture const>(std::move(painted));
    } else if (message.whole == Whole::InParts) {
        if (!now.scroll || message.width < 0 || message.width > largest_side || message.height < 0 || message.height > largest_side)
            return std::nullopt;
        now.picture = std::make_shared<PagePicture const>(now.scroll, message.width, message.height, message.background);
    }
    if (message.patches) {
        if (message.patches->size() > most_listed)
            return std::nullopt;
        auto patches = std::make_shared<PicturePatches>();
        for (SaidPatch const& patch : *message.patches) {
            good = good && sane(patch.rect) && sane(patch.drawn);
            PicturePatch one;
            one.rect = patch.rect;
            one.bitmap = named(patch.bitmap, &Known::bitmaps);
            one.frame = named(patch.frame, &Known::bitmaps);
            one.drawn = patch.drawn;
            one.decoded = named(patch.decoded, &Known::decoded);
            if (patch.placed) {
                SaidPlacement const& is = *patch.placed;
                good = good && is.across.size() <= most_tiles && is.down.size() <= most_tiles && is.across.size() * is.down.size() <= most_tiles
                    && (!is.transform || sane(*is.transform));
                auto placed = std::make_shared<paint::Placement>();
                placed->under = named(is.under, &Known::bitmaps);
                placed->see_through = is.see_through;
                for (auto const& [from, into] : { std::pair(&is.across, &placed->across), std::pair(&is.down, &placed->down) }) {
                    for (SaidSpan const& span : *from) {
                        good = good && sane(span.at) && span.size >= 0 && span.size <= farthest;
                        into->push_back({ span.at, span.size });
                    }
                }
                placed->transform = is.transform;
                one.placed = std::move(placed);
            }
            patches->push_back(std::move(one));
        }
        now.patches = std::move(patches);
    }
    // (All that is new is named: the page sends no picture the window would
    // only hold.)
    for (std::uint64_t const number : numbers)
        good = good && (scroll_known->has(number) || page_known->has(number));
    if (!good)
        return std::nullopt;

    for (std::uint64_t const number : numbers)
        m_last_number = std::max(m_last_number, number);
    for (std::uint64_t const number : message.planes_gone)
        planes.erase(number);
    m_planes = std::move(planes);
    m_last_planes = last_planes;
    if (message.scroll_is != Scroll::AsBefore) {
        m_scroll_known = std::move(scroll_known);
        m_scroll = now.scroll;
    }
    m_page_known = std::move(page_known);
    return now;
}

namespace {

struct SaidIcon {
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::vector<std::uint8_t> pixels;
    template<typename Wire> void fields(Wire& wire) { wire(width, height, pixels); }
};

}

std::vector<std::uint8_t> said_icon(Bitmap const* icon)
{
    WireWriter writer;
    std::optional<SaidIcon> said;
    if (icon && icon->width() > 0 && icon->height() > 0) {
        std::optional<Bitmap> smaller;
        if (int const longest = std::max(icon->width(), icon->height()); longest > most_icon) {
            auto const scaled = [&](int side) { return std::max(1, static_cast<int>(std::int64_t { side } * most_icon / longest)); };
            smaller.emplace(scaled(icon->width()), scaled(icon->height()), Color::rgba(0, 0, 0, 0));
            smaller->draw_scaled(*icon, Rect { 0, 0, smaller->width(), smaller->height() });
            icon = &*smaller;
        }
        PixelView const pixels = icon->pixels();
        said = SaidIcon { icon->width(), icon->height(), { pixels.begin(), pixels.end() } };
    }
    writer(said);
    return writer.take();
}

std::optional<std::shared_ptr<Bitmap const>> read_icon(std::vector<std::uint8_t> const& bytes)
{
    WireReader reader(bytes.data(), bytes.size());
    std::optional<SaidIcon> said;
    reader(said);
    if (!reader.whole())
        return std::nullopt;
    if (!said)
        return std::shared_ptr<Bitmap const>();
    if (said->width <= 0 || said->height <= 0 || said->width > most_icon || said->height > most_icon
        || said->pixels.size() != std::size_t { 4 } * static_cast<std::size_t>(said->width) * static_cast<std::size_t>(said->height))
        return std::nullopt;
    return std::make_shared<Bitmap const>(said->width, said->height, std::move(said->pixels));
}

}
