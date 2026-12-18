// Images.
//   Écrit : P-12 (images au-delà de 4 Gio, drapeau IMG4G).
#include "cases.h"
#include "pattern.h"
#include "vk_context.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace recity::memprobe {

namespace {

constexpr std::uint32_t kImageCount = 18;
constexpr std::uint32_t kImageDim = 4096;          // 4096 * 4096 * 16 o (RGBA32_UINT) = 256 Mio par image
constexpr std::uint32_t kProbeDim = 64;            // 64 * 64 * 16 o = 64 Kio écrits/relus par image
constexpr std::uint64_t kProbeBytes = static_cast<std::uint64_t>(kProbeDim) * kProbeDim * 16;
constexpr std::uint64_t kMinVramBytes = static_cast<std::uint64_t>(kImageCount) * (256ull << 20);   // 4,5 Gio

VkDeviceSize align_up(VkDeviceSize value, VkDeviceSize alignment) noexcept {
    if (alignment <= 1) return value;
    const VkDeviceSize rem = value % alignment;
    return rem == 0 ? value : value + (alignment - rem);
}

void image_barrier(const VkContext& vk, VkCommandBuffer cmd, VkImage image, VkImageLayout old_layout,
                   VkImageLayout new_layout, VkAccessFlags src_access, VkAccessFlags dst_access) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = old_layout;
    b.newLayout = new_layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk.vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                               nullptr, 1, &b);
}

}  // namespace

// P-12 Images au-delà de 4 Gio (drapeau IMG4G), avec --allow-large : une allocation device-local de 4,5 Gio, 18 images
// de 256 Mio liées à la suite, chacune remplie d'une valeur propre puis relue ; values : "img4g" = vrai si une image
// relit la valeur d'une autre. Moins de 4,5 Gio de VRAM : SKIPPED_RESOURCE.
int case_p12(const ChildArgs& args, VkContext* vk, CaseOutput& out) {
    std::uint64_t max_vram = 0;
    for (std::uint32_t i = 0; i < vk->memory_properties.memoryHeapCount; ++i) {
        const VkMemoryHeap& h = vk->memory_properties.memoryHeaps[i];
        if (h.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) max_vram = std::max<std::uint64_t>(max_vram, h.size);
    }
    out.values.field("max_vram_bytes", max_vram);
    if (max_vram < kMinVramBytes) {
        out.note = "VRAM device-local < 4,5 Gio";
        return exit_skipped_resource;
    }
    if (vk->properties.limits.maxImageDimension2D < kImageDim) {
        out.note = "maxImageDimension2D < 4096";
        return exit_unsupported;
    }

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R32G32B32A32_UINT;
    ici.extent = {kImageDim, kImageDim, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    std::vector<VkImage> images(kImageCount, VK_NULL_HANDLE);
    const auto cleanup_images = [&] {
        for (VkImage& img : images) {
            if (img) {
                vk->vk.vkDestroyImage(vk->device, img, nullptr);
                img = VK_NULL_HANDLE;
            }
        }
    };

    for (std::uint32_t i = 0; i < kImageCount; ++i) {
        const VkResult r = vk->vk.vkCreateImage(vk->device, &ici, nullptr, &images[i]);
        if (r != VK_SUCCESS) {
            cleanup_images();
            out.values.field("create_image_result", vk_result_name(r));
            out.note = "vkCreateImage refusé pour image 256 Mio";
            return exit_unsupported;
        }
    }

    VkMemoryRequirements req{};
    vk->vk.vkGetImageMemoryRequirements(vk->device, images[0], &req);
    const VkDeviceSize stride = align_up(req.size, req.alignment);
    const VkDeviceSize alloc_bytes = stride * kImageCount;
    out.values.field("image_count", kImageCount).field("stride_bytes", stride).field("alloc_bytes", alloc_bytes);

    if (vk->caps.max_memory_allocation_size > 0 && vk->caps.max_memory_allocation_size < alloc_bytes) {
        cleanup_images();
        out.note = "maxMemoryAllocationSize < 4,5 Gio";
        return exit_unsupported;
    }
    if (max_vram < alloc_bytes) {
        cleanup_images();
        out.note = "VRAM device-local insuffisante pour 18 images alignées";
        return exit_skipped_resource;
    }

    const auto mem_type = vk->find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!mem_type) {
        cleanup_images();
        out.note = "aucun type mémoire device-local compatible";
        return exit_unsupported;
    }

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = alloc_bytes;
    mai.memoryTypeIndex = *mem_type;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult r = vk->vk.vkAllocateMemory(vk->device, &mai, nullptr, &mem);
    if (r != VK_SUCCESS) {
        cleanup_images();
        out.values.field("alloc_result", vk_result_name(r));
        out.note = "allocation device-local de 4,5 Gio refusée";
        return exit_skipped_resource;
    }

    for (std::uint32_t i = 0; i < kImageCount; ++i) {
        r = vk->vk.vkBindImageMemory(vk->device, images[i], mem, stride * i);
        if (r != VK_SUCCESS) {
            cleanup_images();
            vk->vk.vkFreeMemory(vk->device, mem, nullptr);
            out.values.field("bind_result", vk_result_name(r));
            out.check("bind_images", false);
            return exit_fail;
        }
    }

    Buffer staging;
    if (vk->create_buffer(kProbeBytes, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          staging) != VK_SUCCESS) {
        cleanup_images();
        vk->vk.vkFreeMemory(vk->device, mem, nullptr);
        out.note = "buffer staging de 64 Kio impossible";
        return exit_skipped_resource;
    }

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kProbeDim, kProbeDim, 1};

    // 1. Écrit une valeur propre dans chaque image (0..17).
    bool io_ok = true;
    for (std::uint32_t i = 0; i < kImageCount; ++i) {
        fill_pattern(staging.mapped, kProbeBytes, args.seed + i);
        const VkResult wr = vk->submit([&](VkCommandBuffer cmd) {
            image_barrier(*vk, cmd, images[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                          VK_ACCESS_TRANSFER_WRITE_BIT);
            vk->vk.vkCmdCopyBufferToImage(cmd, staging.buffer, images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                          &region);
            image_barrier(*vk, cmd, images[i], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_TRANSFER_READ_BIT);
        });
        if (wr != VK_SUCCESS) { io_ok = false; break; }
    }

    // 2. Relit chaque image après écriture de toutes les autres (détecte un écrasement au-delà de 4 Gio).
    std::uint32_t mismatched_images = 0;
    if (io_ok) {
        for (std::uint32_t i = 0; i < kImageCount; ++i) {
            fill_pattern(staging.mapped, kProbeBytes, ~(args.seed + i));
            const VkResult rr = vk->submit([&](VkCommandBuffer cmd) {
                vk->vk.vkCmdCopyImageToBuffer(cmd, images[i], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1,
                                              &region);
            });
            if (rr != VK_SUCCESS) { io_ok = false; break; }
            if (check_pattern(staging.mapped, kProbeBytes, args.seed + i).mismatches != 0) ++mismatched_images;
        }
    }

    vk->destroy(staging);
    cleanup_images();
    vk->vk.vkFreeMemory(vk->device, mem, nullptr);

    out.values.field("mismatched_images", mismatched_images).field("img4g", mismatched_images != 0);
    out.check("image_io", io_ok);
    return io_ok ? exit_pass : exit_fail;
}

}  // namespace recity::memprobe
