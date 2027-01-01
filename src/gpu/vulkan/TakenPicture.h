#pragma once

// A picture that another device of the same GPU made and exported, made again
// here over the same memory: how the window's compositor draws what a page's
// own device, or a video decoder, left on the GPU.

#include "gpu/YuvPicture.h"
#include "gpu/raster/DrawnPicture.h"
#include "gpu/vulkan/Device.h"

#include <memory>

namespace sashfold::gpu::vulkan {

// What a page's picture (SharedImage) is made with on both devices, as
// sharing memory this way requires.
constexpr vk::VkFormat shared_image_format = vk::format_r8g8b8a8_unorm;
constexpr vk::VkFlags shared_image_usage
    = vk::image_usage_sampled | vk::image_usage_transfer_dst | vk::image_usage_transfer_src | vk::image_usage_color_attachment;
// And a video frame's planes (SharedPlanes).
constexpr vk::VkFlags shared_plane_usage = vk::image_usage_sampled | vk::image_usage_transfer_src | vk::image_usage_transfer_dst;

struct TakenPicture {
    vk::VkImage image = 0;
    vk::VkDeviceMemory memory = 0;
    vk::VkImageView view = 0;
};

// A picture's memory, made on this device for another of the same GPU to take
// over: what that one has to know goes into `into`, and the descriptor there
// is all that holds the memory. False when it cannot be made.
bool make_memory(Device const& device, int width, int height, vk::VkFormat format, vk::VkFlags usage, SharedPlanes::Plane& into);

// Null when it was taken over, else why not. What was made before it failed
// is in `into` all the same, and the caller's to destroy.
char const* take_over(Device const& device, SharedPlanes::Plane const& plane, vk::VkFormat format, vk::VkFlags usage, TakenPicture& into,
    vk::VkResult& result);

// Reads pages' pictures back for who needs their pixels on the processor.
std::shared_ptr<raster::PixelFetcher> make_pixel_fetcher(std::shared_ptr<Device const> device);

}
