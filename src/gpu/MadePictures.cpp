#include "gpu/MadePictures.h"

#include <utility>

namespace sashfold::gpu {

MadePictures::MadePictures(std::shared_ptr<MadePictures> window)
    : m_window(std::move(window))
{
}

void MadePictures::ask_elsewhere(Asker asker, std::function<void(std::uint64_t)> done)
{
    m_asker = std::move(asker);
    m_done = std::move(done);
}

void MadePictures::set_maker(void const* owner, DeviceIdentity const& device, Maker maker)
{
    std::lock_guard const lock(m_mutex);
    m_owner = owner;
    m_device = device;
    m_maker = std::move(maker);
}

void MadePictures::withdraw_maker(void const* owner)
{
    Maker gone; // let go past the lock, and its device with it
    std::lock_guard const lock(m_mutex);
    if (m_owner != owner)
        return;
    gone.swap(m_maker);
    m_owner = nullptr;
}

std::uint64_t MadePictures::make(Kind kind, DeviceIdentity const& device, int width, int height, SharedPlanes::Plane& into)
{
    if (width <= 0 || height <= 0 || std::int64_t { width } * height > most_pixels)
        return 0;
    if (m_asker)
        return m_asker(kind, device, width, height, into);
    {
        std::lock_guard const lock(m_mutex);
        if (m_made.size() >= most_pictures || m_bytes >= most_bytes)
            return 0;
    }
    Maker maker;
    {
        MadePictures const& of = m_window ? *m_window : *this;
        std::lock_guard const lock(of.m_mutex);
        if (!of.m_maker || !(of.m_device == device))
            return 0;
        maker = of.m_maker;
    }
    auto made = std::make_shared<SharedImage>();
    made->device = device;
    if (!maker(kind, width, height, made->plane))
        return 0;
    into = made->plane;
    into.descriptor = duplicate_descriptor(made->plane.descriptor);
    std::lock_guard const lock(m_mutex);
    m_bytes += made->plane.allocation_size;
    m_made.emplace(++m_last, Made { kind, std::move(made) });
    return m_last;
}

std::shared_ptr<SharedImage const> MadePictures::image(DeviceIdentity const& device, int width, int height)
{
    auto image = std::make_shared<SharedImage>();
    image->device = device;
    image->number = make(Kind::Colors, device, width, height, image->plane);
    if (image->number == 0)
        return nullptr;
    image->from = shared_from_this();
    return image;
}

std::shared_ptr<SharedPlanes const> MadePictures::planes(DeviceIdentity const& device, int width, int height)
{
    auto planes = std::make_shared<SharedPlanes>();
    planes->device = device;
    planes->from = shared_from_this();
    planes->luma_number = make(Kind::Luma, device, width, height, planes->luma);
    if (planes->luma_number != 0)
        planes->chroma_number = make(Kind::Chroma, device, width / 2, height / 2, planes->chroma);
    return planes->chroma_number != 0 ? planes : nullptr;
}

void MadePictures::done(std::uint64_t number)
{
    if (m_done) {
        if (number != 0)
            m_done(number);
        return;
    }
    Made gone; // let go past the lock
    std::lock_guard const lock(m_mutex);
    auto const found = m_made.find(number);
    if (found == m_made.end())
        return;
    m_bytes -= found->second.image->plane.allocation_size;
    gone = std::move(found->second);
    m_made.erase(found);
}

std::shared_ptr<SharedImage const> MadePictures::said(std::uint64_t number, Kind kind) const
{
    std::lock_guard const lock(m_mutex);
    auto const found = m_made.find(number);
    return found != m_made.end() && found->second.kind == kind ? found->second.image : nullptr;
}

std::shared_ptr<SharedImage const> MadePictures::image_said(std::uint64_t number) const { return said(number, Kind::Colors); }

std::shared_ptr<SharedPlanes const> MadePictures::planes_said(std::uint64_t luma, std::uint64_t chroma) const
{
    std::shared_ptr<SharedImage const> const first = said(luma, Kind::Luma);
    std::shared_ptr<SharedImage const> const second = said(chroma, Kind::Chroma);
    if (!first || !second || !(first->device == second->device))
        return nullptr;
    auto planes = std::make_shared<SharedPlanes>();
    planes->device = first->device;
    planes->luma = first->plane;
    planes->luma.descriptor = duplicate_descriptor(first->plane.descriptor);
    planes->chroma = second->plane;
    planes->chroma.descriptor = duplicate_descriptor(second->plane.descriptor);
    return planes;
}

std::optional<DeviceIdentity> MadePictures::device() const
{
    std::lock_guard const lock(m_mutex);
    return m_maker ? std::optional(m_device) : std::nullopt;
}

MadePictures::Counts MadePictures::counts() const
{
    std::lock_guard const lock(m_mutex);
    return { m_made.size(), m_bytes };
}

std::shared_ptr<MadePictures> const& made_pictures()
{
    static std::shared_ptr<MadePictures> const pictures = std::make_shared<MadePictures>();
    return pictures;
}

}
