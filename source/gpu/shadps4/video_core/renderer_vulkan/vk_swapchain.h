// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <mutex>
#include <vector>
#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Frontend {
class WindowSDL;
}

namespace Vulkan {

class Instance;
class Scheduler;

class Swapchain {
public:
    explicit Swapchain(const Instance& instance, const Frontend::WindowSDL& window);
    ~Swapchain();

    /// Creates (or recreates) the swapchain with a given size.
    void Create(u32 width, u32 height);

    /// Recreates the swapchain with a given size and current surface.
    void Recreate(u32 width, u32 height);

    /// Acquires the next image in the swapchain.
    bool AcquireNextImage();

    /// Presents the current image and move to the next one
    bool Present();

    vk::SurfaceKHR GetSurface() const {
        return surface;
    }

    vk::Image Image() const {
        return images[image_index];
    }

    vk::ImageView ImageView() const {
        return images_view[image_index];
    }

    vk::SurfaceFormatKHR GetSurfaceFormat() const {
        return surface_format;
    }

    vk::SwapchainKHR GetHandle() const {
        return swapchain;
    }

    u32 GetWidth() const {
        return width;
    }

    u32 GetHeight() const {
        return height;
    }

    u32 GetImageCount() const {
        return image_count;
    }

    u32 GetFrameIndex() const {
        return frame_index;
    }

    vk::Extent2D GetExtent() const {
        return extent;
    }

    [[nodiscard]] vk::Semaphore GetPresentReadySemaphore() const {
        return present_ready[image_index];
    }

    bool HasHDR() const {
        return supports_hdr;
    }

    void SetHDR(bool hdr);

    /// port: VSync from the in-game menu (PortSettings::vsync); recreates the swapchain when it
    /// changed. Present thread only.
    void UpdateVsync();

    bool GetHDR() const {
        return needs_hdr;
    }

    /// port: headless frame capture (THEORDER_HEADLESS_DUMP=<dir>). Creating the file <dir>/trigger
    /// makes the next presented frame copy the display image into a host buffer (RecordDump, recorded
    /// in the present command stream); FlushDump writes it as <dir>/frame_<n>.bmp once that
    /// submission has completed. Both are no-ops unless THEORDER_HEADLESS=1 is set.
    bool DumpRequested();
    void RecordDump(vk::CommandBuffer cmdbuf, const vk::ImageSubresourceRange& color_range);
    void FlushDump();

private:
    /// Selects the best available swapchain image format
    void FindPresentFormat();

    /// Selects the best available present mode
    void FindPresentMode();

    /// Sets the surface properties according to device capabilities
    void SetSurfaceProperties();

    /// Destroys current swapchain resources
    void Destroy();

    /// Performs creation of image views and framebuffers from the swapchain images
    void SetupImages();

    /// Creates the image acquired and present ready semaphores
    void RefreshSemaphores();

    /// port: THEORDER_HEADLESS=1. Allocates the offscreen images that stand in for the swapchain
    /// images on a display-less machine; Present then only records a fence for the next acquire.
    void CreateOwnedImages();

    /// port: headless frame capture. (Re)allocates the host-visible buffer for one display image.
    void CreateDumpBuffer();

private:
    const Instance& instance;
    const Frontend::WindowSDL& window;
    vk::SwapchainKHR swapchain{};
    vk::SurfaceKHR surface{};
    vk::SurfaceFormatKHR surface_format;
    vk::Format view_format;
    vk::PresentModeKHR present_mode;
    bool vsync = true; ///< the setting present_mode was chosen for
    vk::Extent2D extent;
    vk::SurfaceTransformFlagBitsKHR transform;
    vk::CompositeAlphaFlagBitsKHR composite_alpha;
    std::vector<vk::Image> images;
    std::vector<vk::ImageView> images_view;
    std::vector<vk::Image> owned_images;      ///< headless: the images behind `images`
    std::vector<vk::DeviceMemory> owned_memory;
    std::vector<char> acquire_pending;        ///< headless: an acquire fence was recorded and not yet waited
    vk::Buffer dump_buffer{};                 ///< headless: the last requested display image copy
    vk::DeviceMemory dump_memory{};
    vk::Extent2D dump_extent{};
    bool dump_pending = false;                ///< headless: a copy was recorded and not yet written
    u32 dump_sequence = 0;
    std::vector<vk::Semaphore> present_ready;
    /// port: one acquire fence per frame slot. AcquireNextImage() waits it on the host before the
    /// image is used, which makes "the previous presentation of this image has finished" explicit
    /// (synchronization validation cannot follow the rotating acquire semaphore instead).
    std::vector<vk::Fence> acquire_fence;
    u32 width = 0;
    u32 height = 0;
    u32 image_count = 0;
    u32 image_index = 0;
    u32 frame_index = 0;
    bool needs_recreation = true;
    bool needs_hdr = false;    // The game requested HDR swapchain
    bool supports_hdr = false; // SC supports HDR output
};

} // namespace Vulkan
