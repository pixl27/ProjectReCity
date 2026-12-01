// DXGI flip presentation from a ReCity back buffer. The D3D12 queue and WSI share the Vulkan
// device and queue. The guest back buffer stays in COMMON between calls; only swapchain images
// enter PRESENT_SRC_KHR. An optional capture reads the actual WSI image before presentation.
#include "d3d12_com.h"
#include <dxgi.h>
#include <vulkan/vulkan_win32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <vector>

namespace rt::d3d12 {
namespace {
HRESULT vk_result(const char* operation, VkResult result) {
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) return S_OK;
    std::fprintf(stderr, "[rt] DXGI %s failed: VkResult %d\n", operation, int(result));
    if (result == VK_ERROR_DEVICE_LOST) return DXGI_ERROR_DEVICE_REMOVED;
    if (result == VK_ERROR_OUT_OF_DATE_KHR || result == VK_ERROR_SURFACE_LOST_KHR)
        return DXGI_ERROR_ACCESS_LOST;
    if (result == VK_ERROR_OUT_OF_HOST_MEMORY || result == VK_ERROR_OUT_OF_DEVICE_MEMORY) return E_OUTOFMEMORY;
    return E_FAIL;
}
#define CHECK_VK(call) do { HRESULT hr = vk_result(#call, (call)); if (FAILED(hr)) return hr; } while (false)

struct SurfaceFunctions {
    PFN_vkCreateWin32SurfaceKHR create_surface{};
    PFN_vkDestroySurfaceKHR destroy_surface{};
    PFN_vkGetPhysicalDeviceSurfaceSupportKHR surface_support{};
    PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR capabilities{};
    PFN_vkGetPhysicalDeviceSurfaceFormatsKHR formats{};
    PFN_vkGetPhysicalDeviceFormatProperties format_properties{};
    PFN_vkGetPhysicalDeviceMemoryProperties memory_properties{};
    PFN_vkCreateSwapchainKHR create_swapchain{};
    PFN_vkDestroySwapchainKHR destroy_swapchain{};
    PFN_vkGetSwapchainImagesKHR images{};
    PFN_vkAcquireNextImageKHR acquire{};
    PFN_vkQueuePresentKHR present{};
    PFN_vkCmdBlitImage blit{};
    PFN_vkInvalidateMappedMemoryRanges invalidate{};
    PFN_vkCreateFence create_fence{};
    PFN_vkDestroyFence destroy_fence{};
    PFN_vkResetFences reset_fences{};
    PFN_vkWaitForFences wait_fences{};
    PFN_vkDestroyDebugUtilsMessengerEXT destroy_messenger{};

    bool load(const VulkanDeviceInfo& info) {
        const auto device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
            info.get_instance_proc(info.instance, "vkGetDeviceProcAddr"));
        if (!device_proc) return false;
#define INSTANCE(field, name) field = reinterpret_cast<PFN_##name>(info.get_instance_proc(info.instance, #name)); if (!field) return false
#define DEVICE(field, name) field = reinterpret_cast<PFN_##name>(device_proc(info.device, #name)); if (!field) return false
        INSTANCE(create_surface, vkCreateWin32SurfaceKHR);
        INSTANCE(destroy_surface, vkDestroySurfaceKHR);
        INSTANCE(surface_support, vkGetPhysicalDeviceSurfaceSupportKHR);
        INSTANCE(capabilities, vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
        INSTANCE(formats, vkGetPhysicalDeviceSurfaceFormatsKHR);
        INSTANCE(format_properties, vkGetPhysicalDeviceFormatProperties);
        INSTANCE(memory_properties, vkGetPhysicalDeviceMemoryProperties);
        DEVICE(create_swapchain, vkCreateSwapchainKHR);
        DEVICE(destroy_swapchain, vkDestroySwapchainKHR);
        DEVICE(images, vkGetSwapchainImagesKHR);
        DEVICE(acquire, vkAcquireNextImageKHR);
        DEVICE(present, vkQueuePresentKHR);
        DEVICE(blit, vkCmdBlitImage);
        DEVICE(invalidate, vkInvalidateMappedMemoryRanges);
        DEVICE(create_fence, vkCreateFence);
        DEVICE(destroy_fence, vkDestroyFence);
        DEVICE(reset_fences, vkResetFences);
        DEVICE(wait_fences, vkWaitForFences);
#undef DEVICE
#undef INSTANCE
        return true;
    }
};
} // namespace

struct DesktopPresenter {
    ID3D12CommandQueue* owner;
    const VulkanDeviceInfo& info;
    recity::VulkanContext& context;
    recity::VulkanDeviceFunctions& vk;
    SurfaceFunctions wsi;
    VkExtent2D extent{};
    VkFormat format{};
    VkSurfaceKHR surface{};
    VkDebugUtilsMessengerEXT messenger{};
    std::atomic_uint validation_errors{};
    VkSwapchainKHR swapchain{};
    std::vector<VkImage> images;
    // Both the semaphore and its optional present fence belong to the WSI image.
    struct ImageSync {
        VkSemaphore finished{};
        VkFence present_done{};
        bool present_pending{};
    };
    std::vector<ImageSync> image_sync;
    VkCommandPool pool{};
    struct FrameSlot {
        VkCommandBuffer cmd{};
        VkSemaphore acquired{};
        // The acquire fence also permits cleanup if recording/submission fails after WSI acquisition.
        VkFence acquire_done{};
        VkFence submit_done{};
        bool acquired_without_submit{};
        bool presented{};
        ID3D12Resource* source{};
        VkBuffer capture_buffer{};
        VkDeviceMemory capture_memory{};
        void* mapped{};
        bool coherent{};
    };
    std::array<FrameSlot, 2> slots{};
    size_t oldest{}, pending{}, peak_unretired{};
    std::ofstream capture;
    std::vector<char> rgba;
    UINT64 acquisitions{}, submissions{}, presentations{}, captures{}, queued_waits{};
    UINT64 first_retire_after{}, reuse_retirements{}, shutdown_retirements{}, capture_errors{};
    HRESULT status = S_OK;
    bool present_failed{};
    std::mutex frame_mutex;

    DesktopPresenter(ID3D12CommandQueue* queue, const VulkanDeviceInfo& device, recity::VulkanContext& ctx)
        : owner(queue), info(device), context(ctx), vk(ctx.vk) { owner->AddRef(); }
    ~DesktopPresenter() {
        // Retire transfers and write captures in submission order, including the final partial ring.
        while (pending) {
            const size_t before = pending;
            const HRESULT hr = retire_oldest();
            if (FAILED(hr)) std::fprintf(stderr, "[rt] DXGI final retirement failed: 0x%08lx\n", (unsigned long)hr);
            if (before == pending) break; // device/fence failure; do not spin or read unfinished transfers
            ++shutdown_retirements;
        }
        for (auto& slot : slots) {
            if (slot.acquired_without_submit)
                vk_result("wait for unsubmitted WSI acquisition",
                          wsi.wait_fences(info.device, 1, &slot.acquire_done, VK_TRUE, UINT64_MAX));
        }
        unsigned shutdown_present_fences = 0;
        bool needs_idle = !info.desktop_present_fence_extension || present_failed || pending;
        for (auto& sync : image_sync) {
            if (!sync.present_pending) continue;
            const HRESULT hr = vk_result("wait for presentation at swapchain destruction",
                wsi.wait_fences(info.device, 1, &sync.present_done, VK_TRUE, UINT64_MAX));
            if (FAILED(hr)) needs_idle = true;
            else ++shutdown_present_fences;
        }
        unsigned shutdown_idle_calls = 0;
        if (swapchain && needs_idle) {
            std::lock_guard lock(context.submit_mutex());
            // Compatibility fallback for drivers without present fences or errors during retirement.
            ++shutdown_idle_calls;
            vk_result("queue idle at swapchain destruction", vk.vkQueueWaitIdle(info.queue));
        }
        for (auto& slot : slots) {
            if (slot.source) slot.source->Release();
            if (slot.mapped) vk.vkUnmapMemory(info.device, slot.capture_memory);
            if (slot.capture_buffer) vk.vkDestroyBuffer(info.device, slot.capture_buffer, nullptr);
            if (slot.capture_memory) vk.vkFreeMemory(info.device, slot.capture_memory, nullptr);
            if (slot.acquired) vk.vkDestroySemaphore(info.device, slot.acquired, nullptr);
            if (slot.acquire_done) wsi.destroy_fence(info.device, slot.acquire_done, nullptr);
            if (slot.submit_done) wsi.destroy_fence(info.device, slot.submit_done, nullptr);
        }
        for (const auto& sync : image_sync) {
            if (sync.finished) vk.vkDestroySemaphore(info.device, sync.finished, nullptr);
            if (sync.present_done) wsi.destroy_fence(info.device, sync.present_done, nullptr);
        }
        if (pool) vk.vkDestroyCommandPool(info.device, pool, nullptr);
        if (swapchain) wsi.destroy_swapchain(info.device, swapchain, nullptr);
        if (surface) wsi.destroy_surface(info.instance, surface, nullptr);
        if (messenger) wsi.destroy_messenger(info.instance, messenger, nullptr);
        if (swapchain) {
            std::fprintf(stderr, "[rt] DXGI WSI retirement=%s extension=%s shutdown_present_fences=%u\n",
                shutdown_idle_calls ? "queue_idle" : "present_fences",
                info.desktop_present_fence_extension ? info.desktop_present_fence_extension : "none",
                shutdown_present_fences);
        }
        if (capture.is_open()) {
            std::fprintf(stderr, "[rt] DXGI WSI queue_waits=%llu\n", queued_waits);
            std::fprintf(stderr, "[rt] DXGI WSI acquire=%llu submit=%llu present=%llu capture=%llu\n",
                         acquisitions, submissions, presentations, captures);
            std::fprintf(stderr, "[rt] DXGI WSI slots=%zu peak_unretired=%zu first_retire_after=%llu "
                         "reuse_retirements=%llu shutdown_retirements=%llu shutdown_idle_calls=%u capture_errors=%llu\n",
                         slots.size(), peak_unretired, first_retire_after, reuse_retirements, shutdown_retirements,
                         shutdown_idle_calls, capture_errors);
            if (messenger) std::fprintf(stderr, "[rt] DXGI WSI validation_errors=%u\n", validation_errors.load());
        }
        owner->Release();
    }

    HRESULT open_capture() {
        const DWORD size = GetEnvironmentVariableW(L"RECITY_PRESENT_CAPTURE", nullptr, 0);
        if (!size) return S_OK;
        std::vector<wchar_t> path(size);
        const DWORD length = GetEnvironmentVariableW(L"RECITY_PRESENT_CAPTURE", path.data(), size);
        if (!length || length >= size) return E_INVALIDARG;
        capture.open(std::filesystem::path(path.data()), std::ios::binary | std::ios::trunc);
        if (!capture) return HRESULT_FROM_WIN32(ERROR_OPEN_FAILED);
        return S_OK;
    }
    HRESULT create_capture_buffer(FrameSlot& slot) {
        VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer.size = VkDeviceSize(extent.width) * extent.height * 4;
        buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        buffer.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        CHECK_VK(vk.vkCreateBuffer(info.device, &buffer, nullptr, &slot.capture_buffer));
        VkMemoryRequirements req{};
        vk.vkGetBufferMemoryRequirements(info.device, slot.capture_buffer, &req);
        VkPhysicalDeviceMemoryProperties props{};
        wsi.memory_properties(info.physical, &props);
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
            const auto flags = props.memoryTypes[i].propertyFlags;
            if (!(req.memoryTypeBits & (1u << i)) || !(flags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) continue;
            type = i;
            slot.coherent = (flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
            if (slot.coherent) break;
        }
        if (type == UINT32_MAX) return DXGI_ERROR_UNSUPPORTED;
        VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = type;
        CHECK_VK(vk.vkAllocateMemory(info.device, &alloc, nullptr, &slot.capture_memory));
        CHECK_VK(vk.vkBindBufferMemory(info.device, slot.capture_buffer, slot.capture_memory, 0));
        CHECK_VK(vk.vkMapMemory(info.device, slot.capture_memory, 0, VK_WHOLE_SIZE, 0, &slot.mapped));
        if (format == VK_FORMAT_B8G8R8A8_UNORM) rgba.resize(static_cast<size_t>(buffer.size));
        return S_OK;
    }
    HRESULT initialize(HWND window, UINT width, UINT height) {
        if (!wsi.load(info)) return DXGI_ERROR_UNSUPPORTED;
        if (info.desktop_validation_messages) {
            const auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
                info.get_instance_proc(info.instance, "vkCreateDebugUtilsMessengerEXT"));
            wsi.destroy_messenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                info.get_instance_proc(info.instance, "vkDestroyDebugUtilsMessengerEXT"));
            if (!create || !wsi.destroy_messenger) return E_FAIL;
            VkDebugUtilsMessengerCreateInfoEXT ci{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
            ci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            ci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
            ci.pUserData = this;
            ci.pfnUserCallback = validation;
            CHECK_VK(create(info.instance, &ci, nullptr, &messenger));
        }
        VkWin32SurfaceCreateInfoKHR surface_info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        surface_info.hinstance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(window, GWLP_HINSTANCE));
        surface_info.hwnd = window;
        CHECK_VK(wsi.create_surface(info.instance, &surface_info, nullptr, &surface));
        VkBool32 supported = VK_FALSE;
        CHECK_VK(wsi.surface_support(info.physical, info.queue_family, surface, &supported));
        if (!supported) {
            std::fprintf(stderr, "[rt] DXGI: graphics queue family %u cannot present to this HWND\n", info.queue_family);
            return DXGI_ERROR_UNSUPPORTED;
        }
        VkSurfaceCapabilitiesKHR caps{};
        CHECK_VK(wsi.capabilities(info.physical, surface, &caps));
        extent = caps.currentExtent;
        if (extent.width == UINT32_MAX) {
            RECT client{};
            if (!GetClientRect(window, &client) || client.right <= 0 || client.bottom <= 0)
                return DXGI_ERROR_INVALID_CALL;
            extent = {static_cast<uint32_t>(client.right), static_cast<uint32_t>(client.bottom)};
        }
        if (width != extent.width || height != extent.height) {
            std::fprintf(stderr, "[rt] DXGI: scaling %ux%u back buffers to a %ux%u client is unsupported\n",
                         width, height, extent.width, extent.height);
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (!extent.width || !extent.height || extent.width < caps.minImageExtent.width ||
            extent.height < caps.minImageExtent.height || extent.width > caps.maxImageExtent.width ||
            extent.height > caps.maxImageExtent.height) {
            std::fprintf(stderr, "[rt] DXGI: unavailable surface extent %ux%u\n", extent.width, extent.height);
            return DXGI_ERROR_UNSUPPORTED;
        }
        const HRESULT opened = open_capture();
        if (FAILED(opened)) return opened;
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                       (capture.is_open() ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
        if ((caps.supportedUsageFlags & usage) != usage) {
            std::fprintf(stderr, "[rt] DXGI: surface usage %#x does not include %#x\n", caps.supportedUsageFlags, usage);
            return DXGI_ERROR_UNSUPPORTED;
        }
        uint32_t count = 0;
        CHECK_VK(wsi.formats(info.physical, surface, &count, nullptr));
        std::vector<VkSurfaceFormatKHR> formats(count);
        CHECK_VK(wsi.formats(info.physical, surface, &count, formats.data()));
        for (const auto& candidate : formats) {
            if (candidate.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) continue;
            if (candidate.format == VK_FORMAT_R8G8B8A8_UNORM || candidate.format == VK_FORMAT_UNDEFINED) {
                format = VK_FORMAT_R8G8B8A8_UNORM;
                break;
            }
            if (candidate.format == VK_FORMAT_B8G8R8A8_UNORM) format = candidate.format;
        }
        if (!format) {
            std::fprintf(stderr, "[rt] DXGI: surface has no SDR RGBA8/BGRA8 UNORM format\n");
            return DXGI_ERROR_UNSUPPORTED;
        }
        if (format == VK_FORMAT_B8G8R8A8_UNORM) {
            VkFormatProperties src{}, dst{};
            wsi.format_properties(info.physical, VK_FORMAT_R8G8B8A8_UNORM, &src);
            wsi.format_properties(info.physical, format, &dst);
            if (!(src.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
                !(dst.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) return DXGI_ERROR_UNSUPPORTED;
        }
        VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        ci.surface = surface;
        ci.minImageCount = std::max(2u, caps.minImageCount);
        if (caps.maxImageCount && ci.minImageCount > caps.maxImageCount) return DXGI_ERROR_UNSUPPORTED;
        ci.imageFormat = format;
        ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        ci.imageExtent = extent;
        ci.imageArrayLayers = 1;
        ci.imageUsage = usage;
        ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.preTransform = caps.currentTransform;
        for (auto alpha : {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                           VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR}) {
            if (caps.supportedCompositeAlpha & alpha) { ci.compositeAlpha = alpha; break; }
        }
        ci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        ci.clipped = VK_FALSE;
        CHECK_VK(wsi.create_swapchain(info.device, &ci, nullptr, &swapchain));
        CHECK_VK(wsi.images(info.device, swapchain, &count, nullptr));
        images.resize(count);
        CHECK_VK(wsi.images(info.device, swapchain, &count, images.data()));
        std::fprintf(stderr, "[rt] DXGI: Vulkan desktop swapchain %ux%u, back buffer %ux%u, %u images, %s, queue %u, FIFO\n",
                     extent.width, extent.height, width, height, count,
                     format == VK_FORMAT_B8G8R8A8_UNORM ? "BGRA8" : "RGBA8", info.queue_family);
        VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkFenceCreateInfo fence{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        image_sync.resize(count);
        for (auto& sync : image_sync) {
            CHECK_VK(vk.vkCreateSemaphore(info.device, &semaphore, nullptr, &sync.finished));
            if (info.desktop_present_fence_extension)
                CHECK_VK(wsi.create_fence(info.device, &fence, nullptr, &sync.present_done));
        }
        VkCommandPoolCreateInfo cp{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cp.queueFamilyIndex = info.queue_family;
        CHECK_VK(vk.vkCreateCommandPool(info.device, &cp, nullptr, &pool));
        VkCommandBufferAllocateInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cb.commandPool = pool;
        cb.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cb.commandBufferCount = 1;
        for (auto& slot : slots) {
            CHECK_VK(vk.vkAllocateCommandBuffers(info.device, &cb, &slot.cmd));
            CHECK_VK(vk.vkCreateSemaphore(info.device, &semaphore, nullptr, &slot.acquired));
            CHECK_VK(wsi.create_fence(info.device, &fence, nullptr, &slot.acquire_done));
            CHECK_VK(wsi.create_fence(info.device, &fence, nullptr, &slot.submit_done));
            if (capture.is_open()) {
                const HRESULT hr = create_capture_buffer(slot);
                if (FAILED(hr)) return hr;
            }
        }
        return S_OK;
    }
    static VKAPI_ATTR VkBool32 VKAPI_CALL validation(VkDebugUtilsMessageSeverityFlagBitsEXT,
        VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void* user) {
        ++static_cast<DesktopPresenter*>(user)->validation_errors;
        std::fprintf(stderr, "[rt] DXGI Vulkan Validation Error: %s\n", data->pMessage);
        return VK_FALSE;
    }
    void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout before, VkImageLayout after,
                 VkAccessFlags src, VkAccessFlags dst) {
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        b.oldLayout = before;
        b.newLayout = after;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                0, 0, nullptr, 0, nullptr, 1, &b);
    }
    HRESULT record(FrameSlot& slot, VkImage src, VkImage dst) {
        const VkCommandBuffer cmd = slot.cmd;
        CHECK_VK(vk.vkResetCommandBuffer(cmd, 0));
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        CHECK_VK(vk.vkBeginCommandBuffer(cmd, &begin));
        const VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        const VkExtent3D size{extent.width, extent.height, 1};
        barrier(cmd, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        barrier(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        if (format == VK_FORMAT_R8G8B8A8_UNORM) {
            VkImageCopy copy{};
            copy.srcSubresource = copy.dstSubresource = layer;
            copy.extent = size;
            vk.vkCmdCopyImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        } else {
            VkImageBlit blit{};
            blit.srcSubresource = blit.dstSubresource = layer;
            blit.srcOffsets[1] = blit.dstOffsets[1] = {int32_t(extent.width), int32_t(extent.height), 1};
            wsi.blit(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     1, &blit, VK_FILTER_NEAREST);
        }
        barrier(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        if (slot.capture_buffer) {
            barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = layer;
            copy.imageExtent = size;
            vk.vkCmdCopyImageToBuffer(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, slot.capture_buffer, 1, &copy);
            VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
            host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                    0, 1, &host, 0, nullptr, 0, nullptr);
            barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                    VK_ACCESS_TRANSFER_READ_BIT, 0);
        } else {
            barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                    VK_ACCESS_TRANSFER_WRITE_BIT, 0);
        }
        CHECK_VK(vk.vkEndCommandBuffer(cmd));
        return S_OK;
    }
    HRESULT store_capture(const FrameSlot& slot) {
        if (!slot.coherent) {
            VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            range.memory = slot.capture_memory;
            range.size = VK_WHOLE_SIZE;
            CHECK_VK(wsi.invalidate(info.device, 1, &range));
        }
        const size_t bytes = size_t(extent.width) * extent.height * 4;
        auto pixels = static_cast<const char*>(slot.mapped);
        if (!rgba.empty()) {
            std::copy_n(pixels, bytes, rgba.data());
            for (size_t i = 0; i < bytes; i += 4) std::swap(rgba[i], rgba[i + 2]);
            pixels = rgba.data();
        }
        capture.write(pixels, static_cast<std::streamsize>(bytes));
        capture.flush();
        if (!capture) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
        ++captures;
        return S_OK;
    }
    HRESULT retire_oldest() {
        FrameSlot& slot = slots[oldest];
        const VkFence fences[]{slot.acquire_done, slot.submit_done};
        CHECK_VK(wsi.wait_fences(info.device, 2, fences, VK_TRUE, UINT64_MAX));
        if (!first_retire_after) first_retire_after = submissions;
        const HRESULT hr = slot.presented && slot.capture_buffer ? store_capture(slot) : S_OK;
        if (FAILED(hr)) ++capture_errors;
        slot.source->Release();
        slot.source = nullptr;
        slot.presented = false;
        oldest = (oldest + 1) % slots.size();
        --pending;
        return hr;
    }

    HRESULT frame(ID3D12Resource* back_buffer, VkImage src) {
        if (pending == slots.size()) {
            const HRESULT hr = retire_oldest();
            if (FAILED(hr)) return hr;
            ++reuse_retirements;
        }
        FrameSlot& slot = slots[(oldest + pending) % slots.size()];
        const VkFence fences[]{slot.acquire_done, slot.submit_done};
        CHECK_VK(wsi.reset_fences(info.device, 2, fences));
        uint32_t index = 0;
        CHECK_VK(wsi.acquire(info.device, swapchain, UINT64_MAX, slot.acquired, slot.acquire_done, &index));
        ++acquisitions;
        slot.acquired_without_submit = true;
        auto& sync = image_sync[index];
        if (sync.present_pending) {
            CHECK_VK(wsi.wait_fences(info.device, 1, &sync.present_done, VK_TRUE, UINT64_MAX));
            sync.present_pending = false;
            CHECK_VK(wsi.reset_fences(info.device, 1, &sync.present_done));
        }
        const HRESULT recorded = record(slot, src, images[index]);
        if (FAILED(recorded)) return recorded;
        VkPipelineStageFlags wait_at = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        submit.waitSemaphoreCount = 1;
        submit.pWaitSemaphores = &slot.acquired;
        submit.pWaitDstStageMask = &wait_at;
        submit.commandBufferCount = 1;
        submit.pCommandBuffers = &slot.cmd;
        submit.signalSemaphoreCount = 1;
        submit.pSignalSemaphores = &sync.finished;
        VkSwapchainPresentFenceInfoEXT present_fence{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT};
        present_fence.swapchainCount = 1;
        present_fence.pFences = &sync.present_done;
        VkPresentInfoKHR present{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        if (sync.present_done) present.pNext = &present_fence;
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &sync.finished;
        present.swapchainCount = 1;
        present.pSwapchains = &swapchain;
        present.pImageIndices = &index;
        const auto result = submit_desktop_frame(owner, submit, slot.submit_done, wsi.present, present);
        const HRESULT submitted = vk_result("submit desktop transfer", result.submit);
        if (FAILED(submitted)) return submitted;
        ++submissions;
        queued_waits += result.queued_waits;
        slot.acquired_without_submit = false;
        back_buffer->AddRef();
        slot.source = back_buffer;
        ++pending;
        peak_unretired = std::max(peak_unretired, pending);
        const HRESULT hr = vk_result("vkQueuePresentKHR", result.present);
        if (FAILED(hr)) {
            // A failed call may not signal the fence. Still retire this slot's submitted transfer.
            present_failed = true;
            return hr;
        }
        sync.present_pending = sync.present_done != VK_NULL_HANDLE;
        ++presentations;
        slot.presented = true;
        return S_OK;
    }
};

HRESULT create_desktop_presenter(ID3D12CommandQueue* queue, HWND window, UINT width, UINT height, DesktopPresenter** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (!queue || !window || !width || !height) return E_INVALIDARG;
    recity::VulkanContext* context = nullptr;
    const VulkanDeviceInfo* info = desktop_queue_binding(queue, context);
    if (!info) return DXGI_ERROR_UNSUPPORTED;
    try {
        auto result = std::make_unique<DesktopPresenter>(queue, *info, *context);
        const HRESULT hr = result->initialize(window, width, height);
        if (FAILED(hr)) return hr;
        *out = result.release();
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
}
HRESULT desktop_present(DesktopPresenter* presenter, ID3D12Resource* back_buffer) {
    if (!presenter || !back_buffer) return E_INVALIDARG;
    std::lock_guard lock(presenter->frame_mutex);
    if (FAILED(presenter->status)) return presenter->status;
    // Validate before acquire so the caller can correct an invalid transition and retry.
    const VkImage image = vulkan_image(back_buffer);
    if (!image || presenter->context.layout(resource_id(back_buffer), 0) != VK_IMAGE_LAYOUT_GENERAL)
        return DXGI_ERROR_INVALID_CALL;
    presenter->status = presenter->frame(back_buffer, image);
    return presenter->status;
}
void destroy_desktop_presenter(DesktopPresenter* presenter) { delete presenter; }
#undef CHECK_VK
} // namespace rt::d3d12
