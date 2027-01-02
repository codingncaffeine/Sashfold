#include "ui/BrowserImpl.h"

namespace sashfold::ui {

double Browser::Impl::wall_ms()
{
    using namespace std::chrono;
    return static_cast<double>(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count())
        / 1000.0;
}

Browser::Impl::Tab* Browser::Impl::tab_of(dom::Document const* document)
{
    for (Tab& tab : tabs) {
        if (tab.document.get() == document)
            return &tab;
    }
    return nullptr;
}

bool Browser::Impl::page_fullscreen() const
{
    Tab const* const tab = active_tab();
    if (pages_in_engines)
        return tab && tab->page_fullscreen; // as its engine last said
    return fullscreen_document != nullptr && tab && tab->document.get() == fullscreen_document;
}

void Browser::Impl::leave_fullscreen()
{
    if (pages_in_engines) {
        // The page that has the screen is told to give it back; what it
        // says then brings the chrome and the window back.
        for (Tab& tab : tabs) {
            if (tab.page_fullscreen)
                tell_page(tab, news::Act { news::Act::What::LeaveFullscreen });
        }
        return;
    }
    if (fullscreen_document == nullptr)
        return;
    if (Tab* const owner = tab_of(fullscreen_document); owner && owner->realm)
        owner->realm->exit_fullscreen();
    if (fullscreen_document != nullptr) {
        fullscreen_document = nullptr;
        window_request = Browser::WindowRequest::ExitFullscreen;
        dirty.mark();
    }
}

void Browser::Impl::gather_media_controls(layout::Fragment const& fragment, std::vector<dom::Element const*>& out)
{
    if (fragment.media_controls && fragment.element && std::find(out.begin(), out.end(), fragment.element) == out.end())
        out.push_back(fragment.element);
    for (layout::Fragment const& child : fragment.children)
        gather_media_controls(child, out);
}

void Browser::Impl::find_media_controls(layout::Fragment const& fragment, float px, float py, std::optional<MediaControlsAt>& out)
{
    if (fragment.media_controls && fragment.element) {
        layout::Fragment::MediaControlsBox const& box = *fragment.media_controls;
        if (px >= box.x && px < box.x + box.width && py >= box.y && py < box.y + box.height)
            out = MediaControlsAt { fragment.element, box };
    }
    for (layout::Fragment const& child : fragment.children)
        find_media_controls(child, px, py, out);
}

std::optional<Browser::Impl::MediaControlsAt> Browser::Impl::media_controls_at(Tab const& tab, float px, float py) const
{
    std::optional<MediaControlsAt> found;
    find_media_controls(tab.layout.root, px, py, found);
    return found;
}

std::optional<Browser::Impl::MediaControlsAt> Browser::Impl::media_controls_of(Tab const& tab, dom::Element const* element) const
{
    std::optional<MediaControlsAt> found;
    std::function<void(layout::Fragment const&)> walk = [&](layout::Fragment const& fragment) {
        if (fragment.media_controls && fragment.element == element)
            found = MediaControlsAt { element, *fragment.media_controls };
        for (layout::Fragment const& child : fragment.children)
            walk(child);
    };
    walk(tab.layout.root);
    return found;
}

void Browser::Impl::update_media_controls(Tab& tab)
{
    if (!tab.realm || !tab.document || tab.media_controlled.empty())
        return;
    double const now = script_now();
    bool repaint = false;
    std::vector<dom::Element const*> fresh;
    for (dom::Element const* element : tab.media_controlled) {
        if (!element->is_connected())
            continue;
        std::optional<bindings::MediaStatus> const status = tab.realm->media_status(*element);
        if (!status)
            continue;
        std::shared_ptr<layout::MediaControlsView>& slot = media_view(tab, element);
        if (!slot) {
            slot = std::make_shared<layout::MediaControlsView>();
            fresh.push_back(element);
        }
        layout::MediaControlsView next = *slot;
        next.paused = status->paused;
        next.ended = status->ended;
        next.waiting = status->waiting;
        next.muted = status->muted;
        next.failed = status->failed;
        next.fullscreen = status->fullscreen;
        next.volume = status->volume;
        next.duration = status->duration;
        next.buffered = status->buffered;
        next.position = status->position;
        next.focused = tab.controls.focused == element;
        if (element->is_html("video")) {
            auto const until = tab.media_bar_until.find(element);
            bool const lingering = until != tab.media_bar_until.end() && now < until->second;
            next.bar_shown = next.paused || next.ended || next.focused || next.scrubbing.has_value() || lingering
                || (media_drag && media_drag->element == element);
        }
        // The position counts where it shows: the second written and the
        // thumb's place along the line, to a few hundred steps.
        auto const shown = [](layout::MediaControlsView const& v) {
            double const share = std::isfinite(v.duration) && v.duration > 0 ? v.position / v.duration : 0;
            return std::pair { static_cast<long>(std::floor(v.position)), static_cast<long>(std::lround(share * 600)) };
        };
        layout::MediaControlsView same_place = next;
        same_place.position = slot->position;
        if (!(same_place == *slot) || shown(next) != shown(*slot))
            repaint = true;
        *slot = std::move(next);
    }
    if (!fresh.empty()) {
        tab.layout_cache->drop(fresh);
        relayout(tab);
        dirty.mark();
    } else if (repaint) {
        dirty.mark();
    }
}

bool Browser::Impl::press_media_controls(Tab& tab, float px, float py)
{
    std::optional<MediaControlsAt> const at = media_controls_at(tab, px, py);
    if (!at || !tab.realm)
        return false;
    std::shared_ptr<layout::MediaControlsView>& view = media_view(tab, at->element);
    layout::MediaControlsView const looks = view ? *view : layout::MediaControlsView {};
    layout::MediaControlsGeometry const g = layout::media_controls_geometry(at->box.x, at->box.y, at->box.width, at->box.height,
        at->box.video, at->box.scale, looks, at->box.fonts);
    // A video whose bar is down: the press brings it up and does what a
    // press on the picture does.
    layout::MediaControlsHit const hit = layout::media_controls_hit(g, at->box.video, looks, px, py);
    tab.media_bar_until[at->element] = script_now() + media_bar_linger_ms;
    using Part = layout::MediaControlsPart;
    switch (hit.part) {
    case Part::None:
        return true; // the bar's own face
    case Part::Body:
    case Part::Play:
        tab.realm->media_action(*at->element, bindings::MediaAction::TogglePlay);
        break;
    case Part::Mute:
        tab.realm->media_action(*at->element, bindings::MediaAction::ToggleMute);
        break;
    case Part::Fullscreen:
        tab.realm->media_action(*at->element, bindings::MediaAction::ToggleFullscreen);
        break;
    case Part::Timeline:
        media_drag = MediaDrag { at->element, Part::Timeline };
        if (view)
            view->scrubbing = hit.along;
        if (std::isfinite(looks.duration))
            tab.realm->media_action(*at->element, bindings::MediaAction::SeekTo, hit.along * looks.duration);
        break;
    case Part::Volume:
        media_drag = MediaDrag { at->element, Part::Volume };
        tab.realm->media_action(*at->element, bindings::MediaAction::SetVolume, hit.along);
        break;
    }
    update_media_controls(tab);
    dirty.mark();
    return true;
}

void Browser::Impl::drag_media_controls(Tab& tab, float px)
{
    if (!media_drag || !tab.realm)
        return;
    std::optional<MediaControlsAt> const at = media_controls_of(tab, media_drag->element);
    std::shared_ptr<layout::MediaControlsView>& view = media_view(tab, media_drag->element);
    if (!at || !view)
        return;
    layout::MediaControlsGeometry const g = layout::media_controls_geometry(at->box.x, at->box.y, at->box.width, at->box.height,
        at->box.video, at->box.scale, *view, at->box.fonts);
    layout::MediaControlsGeometry::Box const& track = media_drag->part == layout::MediaControlsPart::Timeline ? g.timeline : g.volume;
    if (track.width <= 0)
        return;
    double const along = std::clamp(static_cast<double>((px - track.x) / track.width), 0.0, 1.0);
    if (media_drag->part == layout::MediaControlsPart::Timeline) {
        view->scrubbing = along;
        if (std::isfinite(view->duration))
            tab.realm->media_action(*media_drag->element, bindings::MediaAction::SeekTo, along * view->duration);
    } else {
        tab.realm->media_action(*media_drag->element, bindings::MediaAction::SetVolume, along);
    }
    tab.media_bar_until[media_drag->element] = script_now() + media_bar_linger_ms;
    update_media_controls(tab);
    dirty.mark();
}

void Browser::Impl::release_media_controls(Tab& tab)
{
    if (!media_drag)
        return;
    if (std::shared_ptr<layout::MediaControlsView>& view = media_view(tab, media_drag->element))
        view->scrubbing.reset();
    media_drag.reset();
    update_media_controls(tab);
    dirty.mark();
}

void Browser::Impl::hover_media_controls(Tab& tab, std::optional<std::pair<float, float>> point)
{
    if (tab.media_controlled.empty())
        return;
    std::optional<MediaControlsAt> const at = point ? media_controls_at(tab, point->first, point->second) : std::nullopt;
    for (auto& [element, view] : tab.controls.media) {
        if (!view)
            continue;
        layout::MediaControlsPart part = layout::MediaControlsPart::None;
        if (at && at->element == element) {
            layout::MediaControlsGeometry const g = layout::media_controls_geometry(at->box.x, at->box.y, at->box.width, at->box.height,
                at->box.video, at->box.scale, *view, at->box.fonts);
            part = layout::media_controls_hit(g, at->box.video, *view, point->first, point->second).part;
            if (at->box.video) {
                tab.media_bar_until[element] = script_now() + media_bar_linger_ms;
                if (!view->bar_shown) {
                    view->bar_shown = true;
                    dirty.mark();
                }
            }
        }
        if (view->hover != part) {
            view->hover = part;
            dirty.mark();
        }
    }
}

bool Browser::Impl::media_key(Tab& tab, dom::Element const* focused, KeyEvent const& key)
{
    if (!focused || !tab.realm || key.ctrl || key.alt || !focused->has_attribute("controls")
        || !(focused->is_html("video") || focused->is_html("audio")))
        return false;
    std::optional<bindings::MediaStatus> const status = tab.realm->media_status(*focused);
    if (!status)
        return false;
    using bindings::MediaAction;
    auto act = [&](MediaAction action, double value = 0) {
        tab.realm->media_action(*focused, action, value);
        tab.media_bar_until[focused] = script_now() + media_bar_linger_ms;
        update_media_controls(tab);
        dirty.mark();
        return true;
    };
    switch (key.key) {
    case Key::Space: return act(MediaAction::TogglePlay);
    case Key::Left: return act(MediaAction::SeekBy, -5);
    case Key::Right: return act(MediaAction::SeekBy, 5);
    case Key::Up: return act(MediaAction::SetVolume, std::min(1.0, status->volume + 0.1));
    case Key::Down: return act(MediaAction::SetVolume, std::max(0.0, status->volume - 0.1));
    case Key::Home: return act(MediaAction::SeekTo, 0);
    case Key::End:
        return std::isfinite(status->duration) ? act(MediaAction::SeekTo, status->duration) : false;
    case Key::Letter:
        if (key.letter == U'K')
            return act(MediaAction::TogglePlay);
        if (key.letter == U'M')
            return act(MediaAction::ToggleMute);
        if (key.letter == U'F' && focused->is_html("video"))
            return act(MediaAction::ToggleFullscreen);
        return false;
    default: return false;
    }
}

void Browser::Impl::take_video_frames(Tab& tab)
{
    if (!tab.realm || !tab.document)
        return;
    std::vector<bindings::VideoFrame> const pictures = tab.realm->video_frames();
    if (pictures.empty() && tab.videos_seen.empty())
        return;
    bool lay_out = false;
    std::unordered_map<dom::Element const*, std::pair<std::uint64_t, std::uint64_t>> seen;
    std::unordered_map<Bitmap const*, std::shared_ptr<media::PictureSource>> layers;
    std::unordered_map<dom::Element const*, Tab::CanvasSeen> canvases;
    for (bindings::VideoFrame const& video : pictures) {
        if (video.canvas)
            canvases[video.element] = { video.bitmap, video.frames };
        auto const before = tab.videos_seen.find(video.element);
        // (A picture held for it that is not this one is its poster.)
        auto const held = tab.images.find(video.element);
        if (before == tab.videos_seen.end() || before->second.first != video.shape || held == tab.images.end()
            || held->second.bitmap != video.bitmap) {
            tab.images[video.element] = layout::PageImage { video.bitmap, 1 };
            lay_out = true;
        } else if (before->second.second != video.frames && !video.layer) {
            // (A picture a compositor shows is nothing for the page to
            // paint; nor is a canvas that is laid over the page, whose new
            // drawing the window is handed as it is.)
            if (!video.canvas || !tab.canvases_apart.contains(video.element) || &tab != active_tab())
                video_dirty = true;
            else if (painted_in_parts)
                plane_pictures_dirty = true;
            else
                dirty.covered(); // (its page's own picture has it too: the bands are kept)
        }
        if (video.layer)
            layers[video.bitmap.get()] = video.layer;
        seen[video.element] = { video.shape, video.frames };
    }
    // (The pictures that move and are shown apart are layers too.)
    for (auto const& [where, picture] : tab.moving) {
        if (picture.apart)
            layers[picture.shown.get()] = picture.playing;
    }
    if (layers != tab.video_pipelines) {
        // Another set of places to leave open: painted again, whole.
        tab.video_pipelines = std::move(layers);
        gather_shown_apart(tab);
        dirty.mark();
    }
    for (auto const& [element, last] : tab.videos_seen) {
        if (!seen.contains(element)) {
            tab.images.erase(element);
            lay_out = true;
        }
    }
    tab.videos_seen = std::move(seen);
    tab.canvases = std::move(canvases);
    if (lay_out) {
        relayout(tab);
        dirty.mark();
    }
}

void Browser::Impl::keep_title(Tab& tab)
{
    if (!tab.document || !tab.realm || tab.title_mutations == tab.realm->tree_mutation_count())
        return;
    tab.title_mutations = tab.realm->tree_mutation_count();
    HistoryEntry* const entry = tab.current();
    if (!entry || entry->unloaded)
        return;
    std::string title = find_title(*tab.document);
    if (title != entry->title) {
        entry->title = std::move(title);
        note_title(tab);
        dirty.mark();
    }
}

}
