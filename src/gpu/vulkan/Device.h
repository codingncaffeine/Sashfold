#pragma once

// The GPU as the compositor reaches it on Linux: the Vulkan loader opened
// at run time, a device chosen — the one the desktop itself draws with
// where that is known, else a discrete GPU before an integrated one, and a
// CPU implementation only when asked for (a test) — and one queue that
// draws. What is made on the device is the compositor's
// (gpu/vulkan/Compositor.h).

#include "gpu/YuvPicture.h"
#include "gpu/vulkan/Vulkan.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace sashfold::gpu::vulkan {

struct DeviceWish {
    // A CPU implementation of Vulkan will do.
    bool software_too = false;
    // The device node the display server draws with (a dev_t), when it
    // says: the Vulkan device that is the same one is taken before any
    // other, so a frame is never carried between two GPUs.
    std::optional<std::uint64_t> display_device;
    // The one device that will do, where its pictures are for another process
    // that draws with it.
    std::optional<DeviceIdentity> same_as;
    // Its pictures are handed to the display server as dmabufs: a device
    // that cannot export them is no use.
    bool exports = false;
    // It presents to a window of the system's: the instance extension that
    // makes its surfaces ("VK_KHR_win32_surface").
    char const* window_system = nullptr;
};

class Device {
public:
    // Null with `error` saying why: no loader, no driver, no device that
    // will do.
    static std::unique_ptr<Device> open(DeviceWish const& wish, std::string& error);
    ~Device();
    Device(Device const&) = delete;
    Device& operator=(Device const&) = delete;

    vk::Functions const& vk() const { return m_vk; }
    vk::VkDevice device() const { return m_device; }
    vk::VkInstance instance() const { return m_instance; }
    vk::VkPhysicalDevice physical() const { return m_physical; }
    // The queue is one, for whoever draws on the device from whichever
    // thread: each hands it work through here, one at a time.
    vk::VkResult submit(vk::VkSubmitInfo const& work, vk::VkFence fence) const;
    vk::VkResult present(vk::VkPresentInfoKHR const& shown) const;
    // Until everything handed over so far is done.
    void wait_idle() const;
    std::uint32_t queue_family() const { return m_queue_family; }
    std::string const& name() const { return m_name; }
    bool is_software() const { return m_software; }
    // Pictures can be exported as dmabufs, with their layouts named by
    // DRM format modifiers.
    bool exports() const { return m_exports; }
    // Ownership of an exported picture can be handed to who reads it
    // (VK_EXT_queue_family_foreign).
    bool hands_over() const { return m_hands_over; }
    std::uint32_t largest_picture() const { return m_largest_picture; }
    // Which GPU this is, where the device can take over pictures another
    // device of the same GPU left on it (gpu/YuvPicture.h).
    std::optional<DeviceIdentity> const& identity() const { return m_identity; }
    // A kind of memory among `bits` with all of `wanted`.
    std::optional<std::uint32_t> memory_type(std::uint32_t bits, vk::VkFlags wanted) const;

private:
    Device() = default;
    template<typename F>
    bool instance_function(char const* name, F& into)
    {
        into = reinterpret_cast<F>(m_vk.get_instance_proc_addr(m_instance, name));
        return into != nullptr;
    }
    template<typename F>
    bool device_function(char const* name, F& into)
    {
        into = reinterpret_cast<F>(m_vk.get_device_proc_addr(m_device, name));
        return into != nullptr;
    }
    bool load(DeviceWish const& wish, std::string& error);
    bool choose(DeviceWish const& wish, std::string& error);
    bool create(std::string& error);

    vk::Functions m_vk;
    vk::VkInstance m_instance = nullptr;
    vk::VkPhysicalDevice m_physical = nullptr;
    vk::VkDevice m_device = nullptr;
    vk::VkQueue m_queue = nullptr;
    mutable std::mutex m_queue_mutex;
    std::uint32_t m_queue_family = 0;
    vk::VkPhysicalDeviceMemoryProperties m_memory {};
    std::string m_name;
    bool m_software = false;
    bool m_exports = false;
    bool m_presents = false;
    bool m_hands_over = false;
    std::uint32_t m_largest_picture = 0;
    std::optional<DeviceIdentity> m_identity;
};

}
