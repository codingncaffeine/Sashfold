#include "gpu/FramePlan.h"

#include "gpu/raster/DrawnPicture.h"

#include <algorithm>
#include <cstring>

namespace sashfold::gpu {

void compose(FramePlan const& plan, Bitmap& frame)
{
    if (frame.width() != plan.width || frame.height() != plan.height)
        frame = Bitmap(plan.width, plan.height, plan.background);
    else
        frame.fill_rect(Rect { 0, 0, plan.width, plan.height }, plan.background);
    for (Layer const& layer : plan.layers) {
        if (layer.clip.is_empty())
            continue;
        frame.set_clip(layer.clip);
        if (layer.yuv)
            frame.draw_scaled_opaque(layer.yuv->rgba(), layer.dest);
        else if (layer.drawn)
            frame.blit(*layer.drawn->software(), layer.x, layer.y);
        else if (!layer.picture)
            frame.fill_rect(layer.clip, layer.color);
        else if (layer.transform)
            frame.draw_transformed(*layer.picture, *layer.transform, layer.opacity, layer.solid_edges);
        else if (!layer.dest.is_empty())
            frame.draw_scaled_opaque(*layer.picture, layer.dest);
        else if (layer.blend)
            frame.draw(*layer.picture, layer.x, layer.y);
        else
            frame.blit(*layer.picture, layer.x, layer.y);
    }
    frame.set_clip(std::nullopt);
}

void KeepingCompositor::render(FramePlan const& plan, Bitmap& frame)
{
    ++m_frames;
    FramePlan from_copies = plan;
    for (Layer& layer : from_copies.layers) {
        if (!layer.picture)
            continue;
        Bitmap const& picture = *layer.picture;
        Kept& kept = m_kept[layer.picture.get()];
        bool const same = kept.copy && kept.copy->width() == picture.width() && kept.copy->height() == picture.height()
            && !kept.owner.owner_before(layer.picture) && !layer.picture.owner_before(kept.owner);
        bool const seen = same && kept.used == m_frames;
        if (!same || (!seen && kept.version != layer.version && layer.changed.is_empty())) {
            kept.copy = std::make_shared<Bitmap>(picture);
            kept.owner = layer.picture;
        } else if (!seen && kept.version != layer.version) {
            // The part named, and no more.
            int const x0 = std::max(layer.changed.x, 0);
            int const y0 = std::max(layer.changed.y, 0);
            int const x1 = std::min(layer.changed.right(), picture.width());
            int const y1 = std::min(layer.changed.bottom(), picture.height());
            if (x1 > x0) {
                for (int row = y0; row < y1; ++row) {
                    std::size_t const at = (static_cast<std::size_t>(row) * static_cast<std::size_t>(picture.width()) + static_cast<std::size_t>(x0)) * 4u;
                    std::memcpy(kept.copy->writable_pixels().data() + at, picture.pixels().data() + at, static_cast<std::size_t>(x1 - x0) * 4u);
                }
            }
        }
        kept.version = layer.version;
        kept.used = m_frames;
        layer.picture = kept.copy;
    }
    compose(from_copies, frame);
    for (auto it = m_kept.begin(); it != m_kept.end();) {
        if (it->second.used != m_frames && it->second.owner.expired())
            it = m_kept.erase(it);
        else
            ++it;
    }
}

}
