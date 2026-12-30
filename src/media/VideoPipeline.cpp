#include "media/VideoPipeline.h"

#include "media/Yuv.h"

#include <algorithm>
#include <utility>

namespace sashfold::media {

namespace {

// Pictures made and not yet taken: a frame or two ahead of the tick, and
// few enough that a 4K stream's hold no more than a hundred megabytes.
constexpr std::size_t ready_limit = 3;
// How far past a frame, in decoding order, one that is shown before it can
// stand: no codec here reorders across more than its 16 reference frames,
// each of which may be two fields.
constexpr std::size_t reorder_window = 32;

}

std::unique_ptr<VideoPipeline> VideoPipeline::open(std::string const& codec_id, std::span<std::uint8_t const> codec_private, std::string& error)
{
    std::unique_ptr<FrameDecoder> decoder = open_frame_decoder(codec_id, codec_private, error);
    if (!decoder)
        return nullptr;
    return std::make_unique<VideoPipeline>(std::move(decoder));
}

VideoPipeline::VideoPipeline(std::unique_ptr<FrameDecoder> decoder)
    : m_decoder(std::move(decoder))
    , m_device(m_decoder->device())
    , m_thread([this] { run(); })
{
}

VideoPipeline::VideoPipeline(std::unique_ptr<Vp9Accelerator> accelerator)
    : VideoPipeline(vp9_frame_decoder(std::move(accelerator)))
{
}

VideoPipeline::~VideoPipeline()
{
    {
        std::lock_guard const lock(m_mutex);
        m_stop = true;
    }
    m_wake.notify_all();
    m_thread.join();
}

std::string VideoPipeline::device() const
{
    std::lock_guard const lock(m_mutex);
    return m_device;
}

std::int64_t VideoPipeline::now_locked() const
{
    return m_clock ? m_clock->now_ns() : m_now_ns;
}

std::int64_t VideoPipeline::until_locked() const
{
    return m_clock ? m_clock->now_ns() + m_ahead_ns : m_until_ns;
}

void VideoPipeline::note_shown_locked()
{
    auto const now = std::chrono::steady_clock::now();
    if (m_shown_at != std::chrono::steady_clock::time_point {})
        m_longest_wait_ms = std::max(m_longest_wait_ms, std::chrono::duration<double, std::milli>(now - m_shown_at).count());
    m_shown_at = now;
}

void VideoPipeline::push(std::int64_t time_ns, std::vector<std::uint8_t> data)
{
    {
        std::lock_guard const lock(m_mutex);
        m_queue.push_back({ time_ns, std::move(data), nullptr, {} });
    }
    m_wake.notify_all();
}

void VideoPipeline::push(std::int64_t time_ns, std::vector<std::uint8_t> data, std::shared_ptr<SampleEncryption const> encryption,
    std::array<std::uint8_t, 16> const& key)
{
    {
        std::lock_guard const lock(m_mutex);
        m_queue.push_back({ time_ns, std::move(data), std::move(encryption), key });
    }
    m_wake.notify_all();
}

void VideoPipeline::set_clock(std::int64_t now_ns, std::int64_t until_ns)
{
    {
        std::lock_guard const lock(m_mutex);
        if (m_now_ns == now_ns && m_until_ns == until_ns) {
            // Playback stands: the wait for the next picture is not a stutter.
            m_shown_at = {};
            return;
        }
        m_now_ns = now_ns;
        m_until_ns = until_ns;
        // Pictures a later one due by now replaces will never be shown:
        // they give their room to the frames after.
        while (m_ready.size() >= 2 && m_ready[1].time_ns <= now_ns) {
            m_spare.push_back(std::move(m_ready.front().rgba));
            m_ready.pop_front();
        }
    }
    m_wake.notify_all();
}

void VideoPipeline::flush()
{
    std::shared_ptr<std::function<void()> const> waker;
    {
        std::lock_guard const lock(m_mutex);
        m_queue.clear();
        for (VideoPicture& picture : m_ready)
            m_spare.push_back(std::move(picture.rgba));
        m_ready.clear();
        m_generation++;
        m_made_since_flush = 0;
        m_decoded_to_ns.reset();
        m_taken_ns.reset();
        m_shown_at = {};
        waker = m_waker;
    }
    m_wake.notify_all();
    if (waker)
        (*waker)();
}

bool VideoPipeline::drop_from(std::int64_t time_ns)
{
    std::lock_guard const lock(m_mutex);
    if (m_decoded_to_ns && *m_decoded_to_ns >= time_ns)
        return false;
    while (!m_queue.empty() && m_queue.back().time_ns >= time_ns)
        m_queue.pop_back();
    return true;
}

std::optional<VideoPicture> VideoPipeline::take(std::int64_t now_ns)
{
    std::optional<VideoPicture> chosen;
    {
        std::lock_guard const lock(m_mutex);
        while (!m_ready.empty() && m_ready.front().time_ns <= now_ns) {
            if (chosen)
                m_spare.push_back(std::move(chosen->rgba));
            chosen = std::move(m_ready.front());
            m_ready.pop_front();
            // Never back to a picture older than the one handed out last.
            if (m_taken_ns && chosen->time_ns < *m_taken_ns) {
                m_spare.push_back(std::move(chosen->rgba));
                chosen.reset();
            }
        }
        if (chosen) {
            m_taken_ns = chosen->time_ns;
            m_counts.shown++;
            note_shown_locked();
        }
    }
    if (chosen)
        m_wake.notify_all(); // room to make more
    return chosen;
}

void VideoPipeline::recycle(std::vector<std::uint8_t> rgba)
{
    std::lock_guard const lock(m_mutex);
    if (m_spare.size() <= ready_limit)
        m_spare.push_back(std::move(rgba));
}

void VideoPipeline::follow(std::shared_ptr<PlaybackClock const> clock, std::int64_t ahead_ns)
{
    {
        std::lock_guard const lock(m_mutex);
        m_clock = std::move(clock);
        m_ahead_ns = ahead_ns;
    }
    m_wake.notify_all();
}

bool VideoPipeline::follows() const
{
    std::lock_guard const lock(m_mutex);
    return m_clock != nullptr;
}

void VideoPipeline::clock_changed()
{
    std::shared_ptr<std::function<void()> const> waker;
    {
        std::lock_guard const lock(m_mutex);
        if (m_clock && !m_clock->advancing())
            m_shown_at = {}; // playback stands: the wait for the next picture is not a stutter
        waker = m_waker;
    }
    m_wake.notify_all();
    if (waker)
        (*waker)();
}

std::shared_ptr<ShownPicture const> VideoPipeline::show()
{
    bool took = false;
    std::shared_ptr<ShownPicture> current;
    {
        std::lock_guard const lock(m_mutex);
        std::int64_t const now = now_locked();
        std::optional<VideoPicture> chosen;
        while (!m_ready.empty() && m_ready.front().time_ns <= now) {
            if (chosen)
                m_spare.push_back(std::move(chosen->rgba));
            chosen = std::move(m_ready.front());
            m_ready.pop_front();
            // Never back to a picture older than the one shown last.
            if (m_taken_ns && chosen->time_ns < *m_taken_ns) {
                m_spare.push_back(std::move(chosen->rgba));
                chosen.reset();
            }
        }
        if (chosen) {
            m_taken_ns = chosen->time_ns;
            // The picture shown until now gives its buffer back, unless
            // someone is still showing it.
            if (m_shown && !m_shown->decoded && m_shown.use_count() == 1 && m_spare.size() <= ready_limit)
                m_spare.push_back(std::move(m_shown->bitmap.writable_pixels()));
            m_shown = std::make_shared<ShownPicture>();
            m_shown->time_ns = chosen->time_ns;
            m_shown->serial = ++m_counts.shown;
            m_shown->width = chosen->width;
            m_shown->height = chosen->height;
            if (chosen->decoded)
                m_shown->decoded = std::move(chosen->decoded);
            else
                m_shown->bitmap = Bitmap(chosen->width, chosen->height, std::move(chosen->rgba));
            note_shown_locked();
            took = true;
        }
        current = m_shown;
    }
    if (took)
        m_wake.notify_all(); // room to make more
    return current;
}

void VideoPipeline::keep_decoded(bool keep)
{
    std::lock_guard const lock(m_mutex);
    m_keep_decoded = keep;
}

std::shared_ptr<ShownPicture const> VideoPipeline::shown() const
{
    std::lock_guard const lock(m_mutex);
    return m_shown;
}

std::optional<std::chrono::nanoseconds> VideoPipeline::next_picture_in() const
{
    std::lock_guard const lock(m_mutex);
    if (!m_clock || m_ready.empty())
        return std::nullopt;
    std::int64_t const now = now_locked();
    std::int64_t const due = m_ready.front().time_ns;
    if (due <= now)
        return std::chrono::nanoseconds(0);
    double const rate = m_clock->rate();
    if (!m_clock->advancing() || !(rate > 0))
        return std::nullopt;
    return std::chrono::nanoseconds(static_cast<std::int64_t>(static_cast<double>(due - now) / rate));
}

void VideoPipeline::set_waker(std::function<void()> waker)
{
    std::lock_guard const lock(m_mutex);
    m_waker = waker ? std::make_shared<std::function<void()> const>(std::move(waker)) : nullptr;
}

VideoPipeline::Counts VideoPipeline::counts() const
{
    std::lock_guard const lock(m_mutex);
    return m_counts;
}

double VideoPipeline::take_longest_wait_ms()
{
    std::lock_guard const lock(m_mutex);
    return std::exchange(m_longest_wait_ms, 0.0);
}

std::string VideoPipeline::standing() const
{
    std::lock_guard const lock(m_mutex);
    auto const seconds = [](std::int64_t ns) { return std::to_string(static_cast<double>(ns) / 1e9); };
    std::string words = "clock " + seconds(now_locked());
    if (m_clock)
        words += " (" + m_clock->told() + ")";
    words += ", shown " + (m_shown ? seconds(m_shown->time_ns) : std::string("nothing"));
    words += ", " + std::to_string(m_ready.size()) + " made";
    if (!m_ready.empty())
        words += " (" + seconds(m_ready.front().time_ns) + " to " + seconds(m_ready.back().time_ns) + ")";
    words += ", " + std::to_string(m_queue.size()) + " coded";
    if (!m_queue.empty())
        words += " (" + seconds(m_queue.front().time_ns) + " to " + seconds(m_queue.back().time_ns) + ")";
    if (m_busy)
        words += ", decoding";
    return words;
}

std::size_t VideoPipeline::queued() const
{
    std::lock_guard const lock(m_mutex);
    return m_queue.size();
}

void VideoPipeline::release_preroll_locked(bool all_made)
{
    if (m_clock && m_clock->prerolling() && (all_made || m_made_since_flush > m_clock->preroll_pictures()))
        m_clock->release_preroll();
}

bool VideoPipeline::caught_up(std::int64_t now_ns) const
{
    std::lock_guard const lock(m_mutex);
    if (m_busy)
        return false;
    // Frames wait in decoding order: one due by now may stand behind a
    // later one (a B picture behind the P picture it leans on), so the
    // head alone does not say that everything due has been decoded.
    std::size_t looked = 0;
    for (Coded const& waiting : m_queue) {
        if (waiting.time_ns <= now_ns)
            return false;
        if (++looked == reorder_window)
            break;
    }
    return true;
}

void VideoPipeline::run()
{
    std::uint64_t generation = 0;
    std::unique_lock lock(m_mutex);
    for (;;) {
        for (;;) {
            if (m_stop || m_generation != generation)
                break;
            bool const waiting = !m_queue.empty() && m_ready.size() < ready_limit;
            if (waiting && m_queue.front().time_ns < until_locked())
                break;
            // Nothing more to make now: a playback that waits for its first
            // pictures has what there is.
            if (m_made_since_flush > 0)
                release_preroll_locked(true);
            // A frame that waits for its time, under a clock that runs by
            // itself: nobody says when the time has come, so it is looked
            // for again shortly.
            if (waiting && m_clock && m_clock->advancing())
                m_wake.wait_for(lock, std::chrono::milliseconds(4));
            else
                m_wake.wait(lock);
        }
        if (m_stop)
            return;
        if (m_generation != generation) {
            generation = m_generation;
            m_decoder->reset();
            continue;
        }
        Coded coded = std::move(m_queue.front());
        m_queue.pop_front();
        m_decoded_to_ns = coded.time_ns;
        m_busy = true;
        // A later frame already due would be shown in this one's place.
        // Frames wait in decoding order, which a stream with B pictures
        // does not keep in step with their times: the one that would take
        // this frame's place is looked for among the next few, not at the
        // head alone. (Judged by the head, the picture at a paused position
        // was made or not by whether the next frame had been queued yet.)
        bool wanted = true;
        {
            std::int64_t const now = now_locked();
            std::size_t looked = 0;
            for (Coded const& later : m_queue) {
                if (later.time_ns > coded.time_ns && later.time_ns <= now) {
                    wanted = false;
                    break;
                }
                if (++looked == reorder_window)
                    break;
            }
            // Or one decoded before it: a picture later than this one that
            // has been handed out, or waits and is due.
            if (m_taken_ns && *m_taken_ns > coded.time_ns)
                wanted = false;
            for (VideoPicture const& made : m_ready) {
                if (made.time_ns > coded.time_ns && made.time_ns <= now)
                    wanted = false;
            }
        }
        std::vector<std::uint8_t> buffer;
        bool const keep = m_keep_decoded;
        if (!keep && !m_spare.empty()) {
            buffer = std::move(m_spare.back());
            m_spare.pop_back();
        }
        lock.unlock();

        Counts counts;
        // An encrypted frame is taken back to the clear here, off the
        // page's thread, just before it is decoded; one whose description
        // does not fit it is a frame that cannot be decoded.
        bool const clear = !coded.encryption || decrypt_sample(*coded.encryption, coded.key, coded.data);
        FrameDecoder::Result result;
        // A picture kept as it was decoded may stay on the GPU that
        // decoded it; one that is to be converted here may not.
        m_decoder->share_pictures(keep);
        if (clear)
            result = m_decoder->decode(coded.data, wanted);
        else
            result.ok = false;
        counts.decoded = result.decoded;
        counts.skipped = result.skipped;
        if (!result.ok)
            counts.failed++;
        std::optional<VideoPicture> made;
        if (result.ok && result.shown) {
            made.emplace();
            made->time_ns = coded.time_ns;
            made->width = result.shown->width;
            made->height = result.shown->height;
            // Kept as it was decoded where whoever shows it makes the colors
            // (a picture that is not 8 bits 4:2:0 is converted all the same).
            if (keep)
                made->decoded = decoded_picture(std::move(*result.shown), result.colour);
            if (!made->decoded) {
                made->rgba = std::move(buffer);
                made->rgba.resize(static_cast<std::size_t>(made->width) * static_cast<std::size_t>(made->height) * 4);
                m_converter.convert(*result.shown, result.colour, made->rgba);
            }
            counts.made++;
        }

        lock.lock();
        m_busy = false;
        if (std::string const& decodes = m_decoder->device(); decodes != m_device)
            m_device = decodes;
        m_counts.decoded += counts.decoded;
        m_counts.failed += counts.failed;
        m_counts.made += counts.made;
        m_counts.skipped += counts.skipped;
        if (made && generation == m_generation) {
            ++m_made_since_flush;
            release_preroll_locked(false);
            // In presentation order: a stream whose pictures are decoded
            // out of it (H.264's B pictures) puts each where its time falls.
            auto place = m_ready.end();
            while (place != m_ready.begin() && std::prev(place)->time_ns > made->time_ns)
                --place;
            m_ready.insert(place, std::move(*made));
            if (std::shared_ptr<std::function<void()> const> const waker = m_waker) {
                lock.unlock();
                (*waker)();
                lock.lock();
            }
        } else if (made) {
            m_spare.push_back(std::move(made->rgba));
        } else if (buffer.capacity() > 0) {
            m_spare.push_back(std::move(buffer));
        }
    }
}

}
