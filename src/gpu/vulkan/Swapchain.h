#pragma once

// A window's pictures as Vulkan presents them (VK_KHR_swapchain), for a
// system whose windows are not handed pictures any other way (Windows): the
// frame a compositor drew into a target of its own is copied into the
// window's next picture and shown at the display's next refresh.

#include "gpu/vulkan/Device.h"

#include <memory>
#include <string>
#include <vector>

namespace sashfold::gpu::vulkan {

class Swapchain {
public:
    // `surface` is the window's, made on the device's instance, and this
    // one's from here on. Null with `error` when the device cannot present
    // to it.
    static std::unique_ptr<Swapchain> create(std::shared_ptr<Device const> device, vk::VkSurfaceKHR surface, std::string& error);
    ~Swapchain();
    Swapchain(Swapchain const&) = delete;
    Swapchain& operator=(Swapchain const&) = delete;

    enum class Shown : std::uint8_t {
        Yes,
        // The window has no pictures to show just now: minimized, or none
        // came free in time. Nothing is wrong.
        Not,
        Failed, // error() says why
    };
    // Shows a picture that is ready to be copied from (Compositor::image_of),
    // scaled when the window is another size. Waits, a while at most, for
    // the display to be done with an earlier one, which is what paces a
    // window that draws all the time.
    Shown show(vk::VkImage picture, int width, int height);
    std::string const& error() const { return m_error; }

private:
    explicit Swapchain(std::shared_ptr<Device const> device);
    bool start();
    bool make(vk::VkSurfaceCapabilitiesKHR const& surface);
    void let_go();
    bool fail(char const* what, vk::VkResult result = vk::success);

    std::shared_ptr<Device const> m_device;
    vk::Functions const& m_vk;
    vk::VkSurfaceKHR m_surface = 0;
    vk::VkSwapchainKHR m_swapchain = 0;
    vk::VkSurfaceFormatKHR m_format { 0, 0 };
    vk::VkExtent2D m_extent { 0, 0 };
    std::vector<vk::VkImage> m_images;
    std::vector<vk::VkSemaphore> m_drawn; // one for each picture: signaled when the copy is done
    vk::VkSemaphore m_free = 0; // signaled when the picture acquired may be written
    vk::VkCommandPool m_pool = 0;
    vk::VkCommandBuffer m_commands = nullptr;
    vk::VkFence m_fence = 0;
    std::string m_error;
};

}
