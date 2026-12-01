// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <limits>
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "port_settings.h"
#include "imgui/renderer/imgui_core.h"
#include "sdl_window.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"

namespace Vulkan {

static constexpr vk::SurfaceFormatKHR SURFACE_FORMAT_HDR = {
    .format = vk::Format::eA2B10G10R10UnormPack32,
    .colorSpace = vk::ColorSpaceKHR::eHdr10St2084EXT,
};

// port: headless presentation. THEORDER_HEADLESS=1 creates no window surface or swapchain: the
// swapchain images are owned offscreen images and Present only records a fence, so the whole
// pipeline renders on a display-less machine (CI, remote GPU box). The per-frame GPU work is the
// same as on a desktop; only the display hand-off is skipped.
static bool Headless() {
    static const bool enabled = [] {
        const char* value = std::getenv("THEORDER_HEADLESS");
        return value && std::atoi(value) != 0;
    }();
    return enabled;
}

// port: THEORDER_HEADLESS_DUMP=<dir>: headless frame capture for build-host checks. Creating the file
// <dir>/trigger captures the next presented frame: the display image is copied to a host buffer in
// the present command stream and written as <dir>/frame_<n>.bmp once that submission has completed.
static std::string DumpDirectory() {
    static const std::string dir = [] {
        const char* value = std::getenv("THEORDER_HEADLESS_DUMP");
        return value && *value ? std::string(value) : std::string();
    }();
    return dir;
}

Swapchain::Swapchain(const Instance& instance_, const Frontend::WindowSDL& window_)
    : instance{instance_}, window{window_},
      surface{Headless() ? vk::SurfaceKHR{} : CreateSurface(instance.GetInstance(), window)} {
    if (Headless()) {
        // No surface to query: a desktop-style 8-bit format and FIFO; nothing is ever displayed.
        surface_format.format = vk::Format::eB8G8R8A8Unorm;
        surface_format.colorSpace = vk::ColorSpaceKHR::eSrgbNonlinear;
        present_mode = vk::PresentModeKHR::eFifo;
        std::puts("Swapchain: headless (THEORDER_HEADLESS=1); frames go to offscreen images");
    } else {
        FindPresentFormat();
        FindPresentMode();
    }

    Create(window.GetWidth(), window.GetHeight());
    ImGui::Core::Initialize(instance, window, image_count, surface_format.format);
}

Swapchain::~Swapchain() {
    Destroy();
    if (surface) {
        instance.GetInstance().destroySurfaceKHR(surface);
    }
}

void Swapchain::Create(u32 width_, u32 height_) {
    width = width_;
    height = height_;
    needs_recreation = false;

    Destroy();

    if (Headless()) {
        CreateOwnedImages();
        SetupImages();
        RefreshSemaphores();
        return;
    }

    SetSurfaceProperties();

    const std::array queue_family_indices = {
        instance.GetGraphicsQueueFamilyIndex(),
        instance.GetPresentQueueFamilyIndex(),
    };

    const bool exclusive = queue_family_indices[0] == queue_family_indices[1];
    const u32 queue_family_indices_count = exclusive ? 1u : 2u;
    const vk::SharingMode sharing_mode =
        exclusive ? vk::SharingMode::eExclusive : vk::SharingMode::eConcurrent;
    const auto format = needs_hdr ? SURFACE_FORMAT_HDR : surface_format;
    const vk::SwapchainCreateInfoKHR swapchain_info = {
        .surface = surface,
        .minImageCount = image_count,
        .imageFormat = format.format,
        .imageColorSpace = format.colorSpace,
        .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = vk::ImageUsageFlagBits::eColorAttachment |
                      vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst,
        .imageSharingMode = sharing_mode,
        .queueFamilyIndexCount = queue_family_indices_count,
        .pQueueFamilyIndices = queue_family_indices.data(),
        .preTransform = transform,
        .compositeAlpha = composite_alpha,
        .presentMode = present_mode,
        .clipped = true,
        .oldSwapchain = nullptr,
    };

    auto [swapchain_result, chain] = instance.GetDevice().createSwapchainKHR(swapchain_info);
    ASSERT_MSG(swapchain_result == vk::Result::eSuccess, "Failed to create swapchain: {}",
               vk::to_string(swapchain_result));
    swapchain = chain;

    SetupImages();
    RefreshSemaphores();
}

void Swapchain::Recreate(u32 width_, u32 height_) {
    LOG_DEBUG(Render_Vulkan, "Recreate the swapchain: width={} height={} HDR={}", width_, height_,
              needs_hdr);
    Create(width_, height_);
}

void Swapchain::SetHDR(bool hdr) {
    if (needs_hdr == hdr) {
        return;
    }
    if (Headless()) {
        return; // offscreen images are 8-bit; no HDR output exists
    }

    auto result = instance.GetDevice().waitIdle();
    if (result != vk::Result::eSuccess) {
        LOG_WARNING(ImGui, "Failed to wait for Vulkan device idle on mode change: {}",
                    vk::to_string(result));
    }

    needs_hdr = hdr;
    Recreate(width, height);
    ImGui::Core::OnSurfaceFormatChange(needs_hdr ? SURFACE_FORMAT_HDR.format
                                                 : surface_format.format);
}

bool Swapchain::AcquireNextImage() {
    vk::Device device = instance.GetDevice();
    if (Headless()) {
        // Round-robin over the owned images; wait the fence Present recorded for this image, so the
        // previous frame that rendered into it has completed exactly as with a real swapchain.
        image_index = frame_index;
        if (acquire_pending[frame_index]) {
            if (device.waitForFences(acquire_fence[frame_index], true, std::numeric_limits<u64>::max()) !=
                vk::Result::eSuccess) {
                LOG_WARNING(Render_Vulkan, "Waiting for the headless acquire fence failed");
            }
            if (device.resetFences(acquire_fence[frame_index]) != vk::Result::eSuccess) {
                LOG_WARNING(Render_Vulkan, "Resetting the headless acquire fence failed");
            }
            acquire_pending[frame_index] = 0;
        }
        return true;
    }
    // port: acquire with a fence and wait it here instead of using a rotating binary semaphore.
    // The host wait makes the "previous presentation of the acquired image has finished" edge
    // visible to synchronization validation; the semaphore form left the chain untracked and
    // produced SYNC-HAZARD-WRITE-AFTER-PRESENT on every repeated image.
    const vk::Result result = device.acquireNextImageKHR(
        swapchain, std::numeric_limits<u64>::max(), VK_NULL_HANDLE, acquire_fence[frame_index],
        &image_index);
    if (result == vk::Result::eSuccess || result == vk::Result::eSuboptimalKHR) {
        const vk::Result wait_result =
            device.waitForFences(acquire_fence[frame_index], true, std::numeric_limits<u64>::max());
        if (wait_result != vk::Result::eSuccess) {
            LOG_WARNING(Render_Vulkan, "Waiting for the acquire fence failed: {}",
                        vk::to_string(wait_result));
        }
        if (const vk::Result reset_result = device.resetFences(acquire_fence[frame_index]);
            reset_result != vk::Result::eSuccess) {
            LOG_WARNING(Render_Vulkan, "Resetting the acquire fence failed: {}",
                        vk::to_string(reset_result));
        }
    }

    switch (result) {
    case vk::Result::eSuccess:
        break;
    case vk::Result::eSuboptimalKHR:
    case vk::Result::eErrorSurfaceLostKHR:
    case vk::Result::eErrorOutOfDateKHR:
    case vk::Result::eErrorUnknown:
        needs_recreation = true;
        break;
    default:
        LOG_CRITICAL(Render_Vulkan, "Swapchain acquire returned unknown result {}",
                     vk::to_string(result));
        UNREACHABLE();
        break;
    }

    return !needs_recreation;
}

bool Swapchain::Present() {
    if (Headless()) {
        // The frame's rendering signals present_ready[image_index]; record its completion on the
        // acquire fence of this image (an empty submit that waits on that semaphore), which the next
        // Acquire of the same image waits. Nothing is handed to a display.
        const vk::PipelineStageFlags wait_stage = vk::PipelineStageFlagBits::eAllCommands;
        const vk::SubmitInfo submit_info = {
            .waitSemaphoreCount = 1,
            .pWaitSemaphores = &present_ready[image_index],
            .pWaitDstStageMask = &wait_stage,
        };
        const vk::Result result =
            instance.GetPresentQueue().submit(submit_info, acquire_fence[image_index]);
        ASSERT_MSG(result == vk::Result::eSuccess, "Headless presentation submit failed: {}",
                   vk::to_string(result));
        acquire_pending[image_index] = 1;
        frame_index = (frame_index + 1) % image_count;
        return true;
    }
    const vk::PresentInfoKHR present_info = {
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &present_ready[image_index],
        .swapchainCount = 1,
        .pSwapchains = &swapchain,
        .pImageIndices = &image_index,
    };

    auto result = instance.GetPresentQueue().presentKHR(present_info);
    if (result == vk::Result::eErrorOutOfDateKHR || result == vk::Result::eSuboptimalKHR) {
        needs_recreation = true;
    } else {
        ASSERT_MSG(result == vk::Result::eSuccess, "Swapchain presentation failed: {}",
                   vk::to_string(result));
    }

    frame_index = (frame_index + 1) % image_count;

    return !needs_recreation;
}

void Swapchain::FindPresentFormat() {
    const auto [formats_result, formats] =
        instance.GetPhysicalDevice().getSurfaceFormatsKHR(surface);
    ASSERT_MSG(formats_result == vk::Result::eSuccess, "Failed to query surface formats: {}",
               vk::to_string(formats_result));

    // Check if the device supports HDR formats. Here we care of Rec.2020 PQ only as it is expected
    // game output. Other variants as e.g. linear Rec.2020 will require additional color space
    // rotation
    supports_hdr =
        std::find_if(formats.begin(), formats.end(), [](const vk::SurfaceFormatKHR& format) {
            return format == SURFACE_FORMAT_HDR;
        }) != formats.end();
    // Also make sure that user allowed us to use HDR
    supports_hdr &= EmulatorSettings.IsHdrAllowed();

    // If there is a single undefined surface format, the device doesn't care, so we'll just use
    // RGBA sRGB.
    if (formats[0].format == vk::Format::eUndefined) {
        surface_format.format = vk::Format::eR8G8B8A8Unorm;
        surface_format.colorSpace = vk::ColorSpaceKHR::eSrgbNonlinear;
        return;
    }

    // Try to find a suitable format.
    for (const vk::SurfaceFormatKHR& sformat : formats) {
        vk::Format format = sformat.format;
        if (format != vk::Format::eR8G8B8A8Unorm && format != vk::Format::eB8G8R8A8Unorm) {
            continue;
        }

        surface_format.format = format;
        surface_format.colorSpace = sformat.colorSpace;
        return;
    }

    UNREACHABLE_MSG("Unable to find required swapchain format!");
}

void Swapchain::FindPresentMode() {
    const auto [modes_result, modes] =
        instance.GetPhysicalDevice().getSurfacePresentModesKHR(surface);
    if (modes_result != vk::Result::eSuccess) {
        LOG_ERROR(Render, "Failed to query available present modes, falling back to Fifo as "
                          "guaranteed supported option.");
        present_mode = vk::PresentModeKHR::eFifo;
        return;
    }

    // port: VSync on is Fifo (no tearing, waits for the display); off is Mailbox when the
    // driver has it, else Immediate (tearing allowed), else Fifo.
    vsync = PortSettings::Get().vsync;
    const auto has = [&](vk::PresentModeKHR mode) { return std::ranges::find(modes, mode) != modes.cend(); };
    present_mode = vsync ? vk::PresentModeKHR::eFifo
                   : has(vk::PresentModeKHR::eMailbox) ? vk::PresentModeKHR::eMailbox
                   : has(vk::PresentModeKHR::eImmediate) ? vk::PresentModeKHR::eImmediate
                                                         : vk::PresentModeKHR::eFifo;
    std::printf("Swapchain: VSync %s (%s)\n", vsync ? "on" : "off", vk::to_string(present_mode).c_str());
}

void Swapchain::UpdateVsync() {
    if (PortSettings::Get().vsync == vsync) {
        return;
    }
    if (Headless()) {
        // No surface to pick a present mode from; the frames are never displayed.
        vsync = PortSettings::Get().vsync;
        return;
    }
    if (const auto result = instance.GetDevice().waitIdle(); result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Failed to wait for the device before a VSync change: {}",
                    vk::to_string(result));
    }
    FindPresentMode();
    Recreate(width, height);
}

void Swapchain::SetSurfaceProperties() {
    const auto [capabilities_result, capabilities] =
        instance.GetPhysicalDevice().getSurfaceCapabilitiesKHR(surface);
    ASSERT_MSG(capabilities_result == vk::Result::eSuccess,
               "Failed to query surface capabilities: {}", vk::to_string(capabilities_result));

    extent = capabilities.currentExtent;
    if (capabilities.currentExtent.width == std::numeric_limits<u32>::max()) {
        extent.width = std::max(capabilities.minImageExtent.width,
                                std::min(capabilities.maxImageExtent.width, width));
        extent.height = std::max(capabilities.minImageExtent.height,
                                 std::min(capabilities.maxImageExtent.height, height));
    }

    // Select number of images in swap chain, we prefer one buffer in the background to work on
    image_count = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0) {
        image_count = std::min(image_count, capabilities.maxImageCount);
    }

    // Prefer identity transform if possible
    transform = vk::SurfaceTransformFlagBitsKHR::eIdentity;
    if (!(capabilities.supportedTransforms & transform)) {
        transform = capabilities.currentTransform;
    }

    // Opaque is not supported everywhere.
    composite_alpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;
    if (!(capabilities.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque)) {
        composite_alpha = vk::CompositeAlphaFlagBitsKHR::eInherit;
    }
}

void Swapchain::Destroy() {
    vk::Device device = instance.GetDevice();
    const auto wait_result = device.waitIdle();
    if (wait_result != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Failed to wait for device to become idle: {}",
                    vk::to_string(wait_result));
    }

    for (auto& image_view : images_view) {
        device.destroyImageView(image_view);
    }
    images_view.clear();

    if (Headless()) {
        images.clear();
        for (auto& memory : owned_memory) {
            device.freeMemory(memory);
        }
        for (auto& image : owned_images) {
            device.destroyImage(image);
        }
        owned_memory.clear();
        owned_images.clear();
        acquire_pending.clear();
        if (dump_buffer) {
            device.destroyBuffer(dump_buffer);
            device.freeMemory(dump_memory);
            dump_buffer = vk::Buffer{};
            dump_memory = vk::DeviceMemory{};
            dump_pending = false;
        }
    }

    if (swapchain) {
        device.destroySwapchainKHR(swapchain);
    }

    for (const auto& sem : present_ready) {
        device.destroySemaphore(sem);
    }
    for (const auto& fence : acquire_fence) {
        device.destroyFence(fence);
    }

    present_ready.clear();
    acquire_fence.clear();
}

void Swapchain::RefreshSemaphores() {
    const vk::Device device = instance.GetDevice();
    present_ready.resize(image_count);

    for (vk::Semaphore& semaphore : present_ready) {
        auto [semaphore_result, sem] = device.createSemaphore({});
        ASSERT_MSG(semaphore_result == vk::Result::eSuccess,
                   "Failed to create present ready semaphore: {}", vk::to_string(semaphore_result));
        semaphore = sem;
    }

    for (u32 i = 0; i < image_count; ++i) {
        SetObjectName(device, present_ready[i], "Swapchain Semaphore: present_ready {}", i);
    }

    acquire_fence.resize(image_count);
    for (u32 i = 0; i < image_count; ++i) {
        auto [fence_result, fence] = device.createFence({});
        ASSERT_MSG(fence_result == vk::Result::eSuccess, "Failed to create acquire fence: {}",
                   vk::to_string(fence_result));
        acquire_fence[i] = fence;
        SetObjectName(device, fence, "Swapchain Fence: acquire {}", i);
    }
}

void Swapchain::CreateOwnedImages() {
    vk::Device device = instance.GetDevice();
    extent = vk::Extent2D{width, height};
    image_count = 3;
    transform = vk::SurfaceTransformFlagBitsKHR::eIdentity;
    composite_alpha = vk::CompositeAlphaFlagBitsKHR::eOpaque;

    const vk::PhysicalDeviceMemoryProperties properties = instance.GetMemoryProperties();
    owned_images.assign(image_count, vk::Image{});
    owned_memory.assign(image_count, vk::DeviceMemory{});
    for (u32 i = 0; i < image_count; ++i) {
        const vk::ImageCreateInfo image_info = {
            .imageType = vk::ImageType::e2D,
            .format = surface_format.format,
            .extent = {extent.width, extent.height, 1},
            .mipLevels = 1,
            .arrayLayers = 1,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferSrc |
                      vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        };
        auto [image_result, image] = device.createImage(image_info);
        ASSERT_MSG(image_result == vk::Result::eSuccess, "Failed to create offscreen image: {}",
                   vk::to_string(image_result));
        owned_images[i] = image;

        const vk::MemoryRequirements requirements = device.getImageMemoryRequirements(image);
        u32 memory_type = 0;
        for (u32 t = 0; t < properties.memoryTypeCount; ++t) {
            if ((requirements.memoryTypeBits & (1u << t)) &&
                (properties.memoryTypes[t].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
                memory_type = t;
                break;
            }
        }
        const vk::MemoryAllocateInfo alloc_info = {
            .allocationSize = requirements.size,
            .memoryTypeIndex = memory_type,
        };
        auto [alloc_result, memory] = device.allocateMemory(alloc_info);
        ASSERT_MSG(alloc_result == vk::Result::eSuccess, "Failed to allocate offscreen image memory: {}",
                   vk::to_string(alloc_result));
        owned_memory[i] = memory;
        ASSERT_MSG(device.bindImageMemory(image, memory, 0) == vk::Result::eSuccess,
                   "Failed to bind offscreen image memory");
        SetObjectName(device, image, "Headless Swapchain Image {}", i);
    }
    acquire_pending.assign(image_count, 0);
}

void Swapchain::SetupImages() {
    vk::Device device = instance.GetDevice();
    if (Headless()) {
        images = owned_images;
    } else {
        auto [images_result, imgs] = device.getSwapchainImagesKHR(swapchain);
        ASSERT_MSG(images_result == vk::Result::eSuccess, "Failed to create swapchain images: {}",
                   vk::to_string(images_result));
        images = std::move(imgs);
    }
    image_count = static_cast<u32>(images.size());
    images_view.resize(image_count);
    for (u32 i = 0; i < image_count; ++i) {
        if (images_view[i]) {
            device.destroyImageView(images_view[i]);
        }
        auto [im_view_result, im_view] = device.createImageView(vk::ImageViewCreateInfo{
            .image = images[i],
            .viewType = vk::ImageViewType::e2D,
            .format = needs_hdr ? SURFACE_FORMAT_HDR.format : surface_format.format,
            .subresourceRange =
                {
                    .aspectMask = vk::ImageAspectFlagBits::eColor,
                    .levelCount = 1,
                    .layerCount = 1,
                },
        });
        ASSERT_MSG(im_view_result == vk::Result::eSuccess, "Failed to create image view: {}",
                   vk::to_string(im_view_result));
        images_view[i] = im_view;
    }

    for (u32 i = 0; i < image_count; ++i) {
        SetObjectName(device, images[i], "Swapchain Image {}", i);
        SetObjectName(device, images_view[i], "Swapchain ImageView {}", i);
    }
}

bool Swapchain::DumpRequested() {
    const std::string dir = DumpDirectory();
    if (!Headless() || dir.empty() || dump_pending) {
        return false;
    }
    const std::string trigger = dir + "/trigger";
    if (!std::filesystem::exists(trigger)) {
        return false;
    }
    std::error_code error;
    std::filesystem::remove(trigger, error);
    return true;
}

void Swapchain::CreateDumpBuffer() {
    vk::Device device = instance.GetDevice();
    if (dump_buffer) {
        device.destroyBuffer(dump_buffer);
        device.freeMemory(dump_memory);
        dump_buffer = vk::Buffer{};
        dump_memory = vk::DeviceMemory{};
    }
    const vk::BufferCreateInfo buffer_info{
        .size = vk::DeviceSize(extent.width) * extent.height * 4,
        .usage = vk::BufferUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    auto [buffer_result, buffer] = device.createBuffer(buffer_info);
    ASSERT_MSG(buffer_result == vk::Result::eSuccess, "Failed to create the headless dump buffer: {}",
               vk::to_string(buffer_result));
    dump_buffer = buffer;
    const vk::MemoryRequirements requirements = device.getBufferMemoryRequirements(dump_buffer);
    const vk::PhysicalDeviceMemoryProperties properties = instance.GetMemoryProperties();
    const vk::MemoryPropertyFlags wanted =
        vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    u32 memory_type = 0;
    for (u32 t = 0; t < properties.memoryTypeCount; ++t) {
        if ((requirements.memoryTypeBits & (1u << t)) && (properties.memoryTypes[t].propertyFlags & wanted) == wanted) {
            memory_type = t;
            break;
        }
    }
    const vk::MemoryAllocateInfo alloc_info = {
        .allocationSize = requirements.size,
        .memoryTypeIndex = memory_type,
    };
    auto [alloc_result, memory] = device.allocateMemory(alloc_info);
    ASSERT_MSG(alloc_result == vk::Result::eSuccess, "Failed to allocate the headless dump buffer memory: {}",
               vk::to_string(alloc_result));
    dump_memory = memory;
    ASSERT_MSG(device.bindBufferMemory(dump_buffer, dump_memory, 0) == vk::Result::eSuccess,
               "Failed to bind the headless dump buffer memory");
    dump_extent = extent;
    SetObjectName(device, dump_buffer, "Headless Dump Buffer");
}

// Presenter thread, after the frame was blitted into the display image (eTransferDstOptimal). The image
// is transitioned to transfer source for the copy and back, so the presenter's own barrier to the
// present layout still finds it in eTransferDstOptimal.
void Swapchain::RecordDump(vk::CommandBuffer cmdbuf, const vk::ImageSubresourceRange& color_range) {
    vk::Device device = instance.GetDevice();
    if (!dump_buffer || dump_extent.width != extent.width || dump_extent.height != extent.height) {
        if (device.waitIdle() != vk::Result::eSuccess) {
            LOG_WARNING(Render_Vulkan, "Waiting for the device before creating the dump buffer failed");
        }
        CreateDumpBuffer();
    }
    const vk::ImageMemoryBarrier to_read{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
        .oldLayout = vk::ImageLayout::eTransferDstOptimal,
        .newLayout = vk::ImageLayout::eTransferSrcOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = images[image_index],
        .subresourceRange = color_range,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                           vk::DependencyFlagBits::eByRegion, {}, {}, to_read);
    const vk::BufferImageCopy region{
        .imageSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1},
        .imageExtent = {extent.width, extent.height, 1},
    };
    cmdbuf.copyImageToBuffer(images[image_index], vk::ImageLayout::eTransferSrcOptimal, dump_buffer, {region});
    const vk::ImageMemoryBarrier to_write{
        .srcAccessMask = vk::AccessFlagBits::eTransferRead,
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        .oldLayout = vk::ImageLayout::eTransferSrcOptimal,
        .newLayout = vk::ImageLayout::eTransferDstOptimal,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = images[image_index],
        .subresourceRange = color_range,
    };
    const vk::MemoryBarrier to_host{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eHostRead,
    };
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
                           vk::DependencyFlagBits::eByRegion, {}, {}, to_write);
    cmdbuf.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eHost,
                           vk::DependencyFlagBits::eByRegion, to_host, {}, {});
    dump_pending = true;
}

// Presenter thread, before the next frame is acquired: the submission that recorded the copy has
// completed once the device is idle (a capture happens on request only, so the wait is acceptable).
void Swapchain::FlushDump() {
    if (!dump_pending) {
        return;
    }
    vk::Device device = instance.GetDevice();
    if (device.waitIdle() != vk::Result::eSuccess) {
        LOG_WARNING(Render_Vulkan, "Waiting for the device before a headless dump failed");
    }
    const size_t bytes = size_t(dump_extent.width) * dump_extent.height * 4;
    std::vector<u8> pixels(bytes);
    auto [map_result, mapped] = device.mapMemory(dump_memory, 0, VK_WHOLE_SIZE);
    ASSERT_MSG(map_result == vk::Result::eSuccess, "Mapping the headless dump buffer failed: {}",
               vk::to_string(map_result));
    std::memcpy(pixels.data(), mapped, bytes);
    device.unmapMemory(dump_memory);
    // BGRA rows as stored top-down: a 32-bit BMP with a negative height keeps them unchanged.
    std::array<u8, 54> header{};
    const auto put = [&header](size_t at, u32 value, size_t count) {
        for (size_t i = 0; i < count; ++i) {
            header[at + i] = u8(value >> (8 * i));
        }
    };
    header[0] = 'B';
    header[1] = 'M';
    put(2, u32(sizeof(header) + bytes), 4);
    put(10, u32(sizeof(header)), 4);
    put(14, 40, 4);
    put(18, dump_extent.width, 4);
    put(22, u32(-s32(dump_extent.height)), 4);
    put(26, 1, 2);
    put(28, 32, 2);
    put(34, u32(bytes), 4);
    const std::string path = std::format("{}/frame_{}.bmp", DumpDirectory(), ++dump_sequence);
    if (FILE* file = std::fopen(path.c_str(), "wb")) {
        std::fwrite(header.data(), 1, header.size(), file);
        std::fwrite(pixels.data(), 1, pixels.size(), file);
        std::fclose(file);
        std::printf("Swapchain: headless frame %u written to %s\n", dump_sequence, path.c_str());
    } else {
        LOG_WARNING(Render_Vulkan, "Cannot write the headless frame {}", path);
    }
    dump_pending = false;
}

} // namespace Vulkan
