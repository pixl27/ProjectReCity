#pragma once

// The execution side of the D3D12 layer, without COM: the per-device Vulkan context (resources, layout tracker,
// image views), queues that execute command lists, and timeline-semaphore fences. The COM objects in
// shims/d3d12_com.cpp are thin wrappers over these. Needs Vulkan 1.2 timeline semaphores; rectangle clears and
// enhanced barriers need the Vulkan 1.3 functions (dynamicRendering, synchronization2) to be enabled.

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include "vulkan_replay.h"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace recity {

struct VulkanDeviceFunctions {
#define RECITY_VK_DEVICE_FUNCTIONS(X)                                                                         \
    X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkResetCommandBuffer)         \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkCreateSemaphore)     \
    X(vkDestroySemaphore) X(vkGetSemaphoreCounterValue) X(vkWaitSemaphores) X(vkSignalSemaphore)               \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkCmdPipelineBarrier) X(vkCmdPipelineBarrier2)                \
    X(vkCmdBindPipeline) X(vkCmdBindVertexBuffers2) X(vkCmdPushConstants) X(vkCmdSetViewport) X(vkCmdSetScissor) \
    X(vkCmdDraw) X(vkCmdBindIndexBuffer) X(vkCmdDrawIndexed) X(vkCmdBindDescriptorSets) X(vkGetBufferDeviceAddress) \
    X(vkCmdClearColorImage) X(vkCmdClearDepthStencilImage) X(vkCmdBeginRendering) X(vkCmdEndRendering)         \
    X(vkCmdClearAttachments) X(vkDeviceWaitIdle) X(vkCreateImage) X(vkDestroyImage)                         \
    X(vkGetImageMemoryRequirements) X(vkBindImageMemory) X(vkCreateBuffer) X(vkDestroyBuffer)                  \
    X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkAllocateMemory) X(vkFreeMemory) X(vkMapMemory)  \
    X(vkUnmapMemory) X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdCopyImage)  \
    X(vkCmdResolveImage) X(vkCmdFillBuffer) X(vkCmdUpdateBuffer) X(vkCreateSampler) X(vkDestroySampler)     \
    X(vkCmdBeginConditionalRenderingEXT) X(vkCmdEndConditionalRenderingEXT) X(vkCreateQueryPool)            \
    X(vkDestroyQueryPool) X(vkCmdResetQueryPool) X(vkCmdBeginQuery) X(vkCmdEndQuery) X(vkCmdWriteTimestamp) \
    X(vkCmdCopyQueryPoolResults) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout)
#define RECITY_VK_MEMBER(name) PFN_##name name = nullptr;
    RECITY_VK_DEVICE_FUNCTIONS(RECITY_VK_MEMBER)
#undef RECITY_VK_MEMBER

    // The Vulkan 1.3 entry points may be null on older devices, the extension ones (conditional rendering) when the
    // extension is not enabled, and the query functions are optional (a list that uses queries without them is
    // unsupported); everything else is required.
    bool load(PFN_vkGetDeviceProcAddr get, VkDevice device) {
#define RECITY_VK_LOAD(name) name = reinterpret_cast<PFN_##name>(get(device, #name));
        RECITY_VK_DEVICE_FUNCTIONS(RECITY_VK_LOAD)
#undef RECITY_VK_LOAD
        return vkCreateCommandPool && vkDestroyCommandPool && vkAllocateCommandBuffers && vkResetCommandBuffer &&
               vkBeginCommandBuffer && vkEndCommandBuffer && vkQueueSubmit && vkQueueWaitIdle && vkCreateSemaphore &&
               vkDestroySemaphore && vkGetSemaphoreCounterValue && vkWaitSemaphores && vkSignalSemaphore &&
               vkCreateImageView && vkDestroyImageView && vkCmdPipelineBarrier && vkCmdClearColorImage &&
               vkCmdClearDepthStencilImage && vkCmdClearAttachments && vkDeviceWaitIdle && vkCreateImage &&
               vkDestroyImage && vkGetImageMemoryRequirements && vkBindImageMemory && vkCreateBuffer &&
               vkDestroyBuffer && vkGetBufferMemoryRequirements && vkBindBufferMemory && vkAllocateMemory &&
               vkFreeMemory && vkMapMemory && vkUnmapMemory && vkCmdCopyBuffer && vkCmdCopyBufferToImage &&
               vkCmdCopyImageToBuffer && vkCmdCopyImage && vkCmdResolveImage && vkCmdFillBuffer &&
               vkCmdUpdateBuffer;
    }
};

// Per device: what the queues share. Resources are registered by their stable ID (the COM resource pointer).
class VulkanContext {
public:
    // conditional_rendering: VK_EXT_conditional_rendering is enabled on `device` (SetPredication).
    VulkanContext(PFN_vkGetDeviceProcAddr get, VkDevice device, bool separate_depth_stencil_layouts,
                  bool conditional_rendering = false, bool robust_buffer_access2 = false)
        : device_(device), tracker_(separate_depth_stencil_layouts) {
        loaded_ = vk.load(get, device);
        replay_.pipeline_barrier = vk.vkCmdPipelineBarrier;
        replay_.clear_color_image = vk.vkCmdClearColorImage;
        replay_.clear_depth_stencil_image = vk.vkCmdClearDepthStencilImage;
        replay_.pipeline_barrier2 = vk.vkCmdPipelineBarrier2;
        replay_.bind_pipeline = vk.vkCmdBindPipeline;
        replay_.bind_descriptor_sets = vk.vkCmdBindDescriptorSets;
        replay_.bind_vertex_buffers = vk.vkCmdBindVertexBuffers2;
        replay_.push_constants = vk.vkCmdPushConstants;
        replay_.set_viewport = vk.vkCmdSetViewport;
        replay_.set_scissor = vk.vkCmdSetScissor;
        replay_.draw = vk.vkCmdDraw;
        replay_.bind_index_buffer = vk.vkCmdBindIndexBuffer;
        replay_.draw_indexed = vk.vkCmdDrawIndexed;
        replay_.robust_buffer_access2 = robust_buffer_access2;
        replay_.begin_rendering = vk.vkCmdBeginRendering;
        replay_.end_rendering = vk.vkCmdEndRendering;
        replay_.clear_attachments = vk.vkCmdClearAttachments;
        replay_.copy_buffer = vk.vkCmdCopyBuffer;
        replay_.copy_buffer_to_image = vk.vkCmdCopyBufferToImage;
        replay_.copy_image_to_buffer = vk.vkCmdCopyImageToBuffer;
        replay_.copy_image = vk.vkCmdCopyImage;
        replay_.resolve_image = vk.vkCmdResolveImage;
        replay_.fill_buffer = vk.vkCmdFillBuffer;
        replay_.update_buffer = vk.vkCmdUpdateBuffer;
        // Called with mutex_ held. A linear search: fine for the first frames, an interval map when it shows.
        replay_.buffer_at = [this](std::uint64_t va, std::uint64_t size, VkBuffer& buffer, VkDeviceSize& offset) {
            for (const auto& [id, b] : resources_) {
                if (b.image || !b.buffer || !b.va || va < b.va || va - b.va >= b.size || size > b.size - (va - b.va))
                    continue;
                buffer = b.buffer;
                offset = b.buffer_offset + (va - b.va);
                return true;
            }
            return false;
        };
        if (conditional_rendering) {  // a driver may hand out these pointers even when the extension is off
            replay_.begin_conditional_rendering = vk.vkCmdBeginConditionalRenderingEXT;
            replay_.end_conditional_rendering = vk.vkCmdEndConditionalRenderingEXT;
        }
        replay_.reset_query_pool = vk.vkCmdResetQueryPool;
        replay_.begin_query = vk.vkCmdBeginQuery;
        replay_.end_query = vk.vkCmdEndQuery;
        replay_.write_timestamp = vk.vkCmdWriteTimestamp;
        replay_.copy_query_pool_results = vk.vkCmdCopyQueryPoolResults;
        replay_.image_view = [this](const ResourceBinding& r, const VkImageSubresourceRange& range) {
            return view(r, range);
        };
        replay_.query_pool = [this](QueryHeapId id) -> QueryPool* {  // called with mutex_ held
            const auto it = query_pools_.find(id);
            return it == query_pools_.end() ? nullptr : &it->second;
        };
        replay_.separate_depth_stencil_layouts = separate_depth_stencil_layouts;
    }

    ~VulkanContext() {
        for (const auto& [key, view] : views_) vk.vkDestroyImageView(device_, view, nullptr);
    }

    VulkanContext(const VulkanContext&) = delete;
    VulkanContext& operator=(const VulkanContext&) = delete;

    bool loaded() const { return loaded_; }
    VkDevice device() const { return device_; }

    // Registers a resource in its D3D12 initial state (a legacy state; images get the matching layout).
    // The image must already be in that layout, e.g. transitioned from UNDEFINED at creation.
    void add_resource(ResourceId id, const ResourceBinding& binding) {
        std::lock_guard lock(mutex_);
        resources_[id] = binding;
    }
    void add_resource(ResourceId id, const ResourceBinding& binding, VkImageLayout current_layout) {
        std::lock_guard lock(mutex_);
        resources_[id] = binding;
        if (binding.image) tracker_.track(id, binding, current_layout);
    }

    void remove_resource(ResourceId id) {
        std::lock_guard lock(mutex_);
        const auto it = resources_.find(id);
        if (it == resources_.end()) return;
        for (auto v = views_.begin(); v != views_.end();) {
            if (std::get<0>(v->first) == it->second.image) {
                vk.vkDestroyImageView(device_, v->second, nullptr);
                v = views_.erase(v);
            } else {
                ++v;
            }
        }
        tracker_.forget(id);
        resources_.erase(it);
    }

    // A query heap, by its stable ID (the COM query heap pointer). The pool stays the caller's to destroy, after
    // remove_query_pool.
    void add_query_pool(QueryHeapId id, const QueryPool& pool) {
        std::lock_guard lock(mutex_);
        query_pools_[id] = pool;
    }
    void remove_query_pool(QueryHeapId id) {
        std::lock_guard lock(mutex_);
        query_pools_.erase(id);
    }

    // VkPhysicalDeviceLimits::timestampPeriod (nanoseconds per tick), or 0 when the queue writes no timestamps
    // (timestampValidBits 0). Set by the device before any queue uses it.
    double timestamp_period() const { return timestamp_period_; }
    void set_timestamp_period(double period) { timestamp_period_ = period; }

    void set_viewport_limits(const VkPhysicalDeviceLimits& limits) {
        replay_.viewport_dimensions = {limits.maxViewportDimensions[0], limits.maxViewportDimensions[1]};
        replay_.viewport_bounds = {limits.viewportBoundsRange[0], limits.viewportBoundsRange[1]};
    }

    // For tests and traces.
    VkImageLayout layout(ResourceId id, std::uint32_t subresource) {
        std::lock_guard lock(mutex_);
        return tracker_.layout(id, subresource);
    }

    // `prepare` is called with the context locked, at the start of the command buffer of every
    // ExecuteCommandLists, before the lists are written: the device brings the bindless set 0 of the translated
    // shaders up to date there (vulkan_bindless.h) and records what the set needs first. When it fails, nothing
    // of that call is executed.
    void set_bindless_prepare(std::function<bool(VkCommandBuffer)> prepare) {
        std::lock_guard lock(mutex_);
        bindless_prepare_ = std::move(prepare);
    }

    // Called after that command buffer's submit: true when it was accepted, false when vkQueueSubmit failed. The
    // set keeps its upload pending in the second case, because the copy never reached the GPU.
    void set_bindless_commit(std::function<void(bool)> commit) {
        std::lock_guard lock(mutex_);
        bindless_commit_ = std::move(commit);
    }

    VulkanDeviceFunctions vk;

    // Vulkan requires external synchronisation of a VkQueue; every D3D12 queue of the device may share one.
    std::mutex& submit_mutex() { return submit_mutex_; }

private:
    friend class VulkanQueue;

    const ResourceBinding* resolve(ResourceId id) const {
        const auto it = resources_.find(id);
        return it == resources_.end() ? nullptr : &it->second;
    }

    // Called with mutex_ held (from prepare). Views live until their image is removed.
    VkImageView view(const ResourceBinding& r, const VkImageSubresourceRange& range) {
        const auto key = std::make_tuple(r.image, range.aspectMask, range.baseMipLevel, range.baseArrayLayer,
                                         range.layerCount, r.format);
        if (const auto it = views_.find(key); it != views_.end()) return it->second;
        VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        info.image = r.image;
        info.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        info.format = r.format;
        info.subresourceRange = range;
        // Reinterpreted RTVs need only color-attachment usage. Inheriting STORAGE usage from the resource
        // would incorrectly require it from an sRGB view, even though this view is never used as storage.
        VkImageViewUsageCreateInfo usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
        usage.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        if (r.rgba8_typeless) info.pNext = &usage;
        VkImageView view = VK_NULL_HANDLE;
        if (vk.vkCreateImageView(device_, &info, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
        views_[key] = view;
        return view;
    }

    VkDevice device_;
    bool loaded_ = false;
    std::mutex mutex_;  // resources, tracker and views; held while a queue prepares and emits
    std::mutex submit_mutex_;
    std::unordered_map<ResourceId, ResourceBinding> resources_;
    LayoutTracker tracker_;
    std::map<std::tuple<VkImage, VkImageAspectFlags, std::uint32_t, std::uint32_t, std::uint32_t, VkFormat>, VkImageView> views_;
    std::function<bool(VkCommandBuffer)> bindless_prepare_;
    std::function<void(bool)> bindless_commit_;
    std::unordered_map<QueryHeapId, QueryPool> query_pools_;  // element pointers stay valid across inserts
    double timestamp_period_ = 0;
    ReplayFunctions replay_;
};

// A Vulkan timeline semaphore with D3D12 fence semantics for the host side.
class VulkanFence {
public:
    VulkanFence(VulkanContext& context, std::uint64_t initial) : context_(context) {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        type.initialValue = initial;
        VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
        if (context.vk.vkCreateSemaphore(context.device(), &info, nullptr, &semaphore_) != VK_SUCCESS)
            semaphore_ = VK_NULL_HANDLE;
    }
    ~VulkanFence() {
        if (semaphore_) context_.vk.vkDestroySemaphore(context_.device(), semaphore_, nullptr);
    }
    VulkanFence(const VulkanFence&) = delete;
    VulkanFence& operator=(const VulkanFence&) = delete;

    VkSemaphore semaphore() const { return semaphore_; }

    std::uint64_t completed() const {
        std::uint64_t value = 0;
        context_.vk.vkGetSemaphoreCounterValue(context_.device(), semaphore_, &value);
        return value;
    }

    // ID3D12Fence::Signal from the CPU. Vulkan timelines only increase: a value at or below the current one is
    // ignored (D3D12 would set it), and the caller is told.
    bool signal(std::uint64_t value) {
        if (value <= completed()) return false;
        VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        info.semaphore = semaphore_;
        info.value = value;
        return context_.vk.vkSignalSemaphore(context_.device(), &info) == VK_SUCCESS;
    }

    // true when the value was reached within the timeout.
    bool wait(std::uint64_t value, std::uint64_t timeout_ns) const {
        VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        info.semaphoreCount = 1;
        info.pSemaphores = &semaphore_;
        info.pValues = &value;
        return context_.vk.vkWaitSemaphores(context_.device(), &info, timeout_ns) == VK_SUCCESS;
    }

private:
    VulkanContext& context_;
    VkSemaphore semaphore_ = VK_NULL_HANDLE;
};

// One D3D12 command queue on one VkQueue. Not thread-safe by itself: D3D12 lets one thread use a queue at a time
// per call, and the COM wrapper serialises its calls.
class VulkanQueue {
public:
    VulkanQueue(VulkanContext& context, VkQueue queue, std::uint32_t family) : context_(context), queue_(queue) {
        auto& vk = context.vk;
        VkCommandPoolCreateInfo pool{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool.queueFamilyIndex = family;
        ok_ = vk.vkCreateCommandPool(context.device(), &pool, nullptr, &pool_) == VK_SUCCESS;
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
        ok_ = ok_ && vk.vkCreateSemaphore(context.device(), &info, nullptr, &progress_) == VK_SUCCESS;
    }

    ~VulkanQueue() {
        auto& vk = context_.vk;
        if (queue_) {
            std::lock_guard lock(context_.submit_mutex());
            vk.vkQueueWaitIdle(queue_);
        }
        if (pool_) vk.vkDestroyCommandPool(context_.device(), pool_, nullptr);
        if (progress_) vk.vkDestroySemaphore(context_.device(), progress_, nullptr);
    }

    VulkanQueue(const VulkanQueue&) = delete;
    VulkanQueue& operator=(const VulkanQueue&) = delete;

    bool ok() const { return ok_; }

    // ExecuteCommandLists: every list is checked before any is written, so a failure submits nothing and leaves
    // the layout tracker as it was. Pending Wait()s are attached to this submission.
    ReplayResult execute(std::span<const CommandList* const> lists) {
        std::lock_guard lock(context_.mutex_);
        std::vector<PreparedList> prepared(lists.size());
        std::vector<std::shared_ptr<void>> draw_objects;
        std::array<const void*, 3> previous{};
        auto keep = [&](size_t slot, const std::shared_ptr<void>& owner) {
            if (owner && previous[slot] != owner.get()) draw_objects.push_back(owner);
            previous[slot] = owner.get();
        };
        LayoutTracker layouts(context_.tracker_.separate_depth_stencil_layouts());
        std::unordered_map<QueryPool*, QueryPool> queries;
        const auto resolve = [&](ResourceId id) {
            const auto* binding = context_.resolve(id);
            if (binding && binding->image) layouts.copy_resource_from(context_.tracker_, id);
            return binding;
        };
        for (std::size_t i = 0; i < lists.size(); ++i) {
            const auto result = prepare(*lists[i], resolve, context_.replay_, prepared[i]);
            if (result != ReplayResult::success) return result;
            for (auto& command : prepared[i].commands)
                if (auto* heap = command.queries)
                    command.queries = &queries.try_emplace(heap, *heap).first->second;
            for (const auto& command : lists[i]->commands()) {
                if (const auto* draw = std::get_if<GraphicsDraw>(&command)) {
                    keep(0, draw->pipeline_owner);
                    keep(1, draw->heap_owners[0]);
                    keep(2, draw->heap_owners[1]);
                }
            }
        }
        auto* slot = acquire();
        if (!slot) return ReplayResult::unsupported;
        const VkCommandBuffer command_buffer = slot->buffer;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (context_.vk.vkBeginCommandBuffer(command_buffer, &begin) != VK_SUCCESS)
            return ReplayResult::unsupported;
        if (context_.bindless_prepare_ && !context_.bindless_prepare_(command_buffer)) {
            if (context_.bindless_commit_) context_.bindless_commit_(false);
            return ReplayResult::unsupported;
        }
        for (const auto& list : prepared) emit(list, command_buffer, context_.replay_, &layouts);
        // A fence wait on the CPU makes GPU writes visible to the host only after a barrier to the host domain:
        // readback buffers are read through Map once the application has waited.
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        context_.vk.vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                         0, 1, &host, 0, nullptr, 0, nullptr);
        const bool submitted = context_.vk.vkEndCommandBuffer(command_buffer) == VK_SUCCESS &&
                               submit(command_buffer, VK_NULL_HANDLE, 0);
        if (submitted) {
            layouts.commit_to(context_.tracker_);
            for (auto& [heap, recorded] : queries) heap->ended = std::move(recorded.ended);
            slot->ticket = submitted_;
            slot->draw_objects = std::move(draw_objects);
        }
        if (context_.bindless_commit_) context_.bindless_commit_(submitted);
        return submitted ? ReplayResult::success : ReplayResult::unsupported;
    }

    // ID3D12CommandQueue::Signal: the fence reaches `value` after all work submitted so far.
    bool signal(VkSemaphore fence, std::uint64_t value) { return submit(VK_NULL_HANDLE, fence, value); }

    // ID3D12CommandQueue::Wait: later submissions wait for the fence. A wait in a Vulkan batch only holds back that
    // batch, so it is kept and attached to the next submission.
    void wait(VkSemaphore fence, std::uint64_t value) {
        waits_.push_back(fence);
        wait_values_.push_back(value);
    }

    bool idle() {
        std::lock_guard lock(context_.submit_mutex());
        return context_.vk.vkQueueWaitIdle(queue_) == VK_SUCCESS;
    }

private:
    struct BufferSlot {
        VkCommandBuffer buffer;
        std::uint64_t ticket;
        std::vector<std::shared_ptr<void>> draw_objects;
    };

    BufferSlot* acquire() {
        std::uint64_t done = 0;
        if (context_.vk.vkGetSemaphoreCounterValue(context_.device(), progress_, &done) != VK_SUCCESS)
            return nullptr;
        for (auto& slot : buffers_) {
            if (slot.ticket > done) continue;
            if (context_.vk.vkResetCommandBuffer(slot.buffer, 0) != VK_SUCCESS) return nullptr;
            slot.draw_objects.clear();
            slot.ticket = 0;
            return &slot;
        }
        VkCommandBufferAllocateInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        info.commandPool = pool_;
        info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        info.commandBufferCount = 1;
        VkCommandBuffer command_buffer = VK_NULL_HANDLE;
        if (context_.vk.vkAllocateCommandBuffers(context_.device(), &info, &command_buffer) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        buffers_.push_back({command_buffer, 0, {}});
        return &buffers_.back();
    }

    bool submit(VkCommandBuffer command_buffer, VkSemaphore fence, std::uint64_t value) {
        const std::uint64_t ticket = submitted_ + 1;
        std::vector<VkSemaphore> signals{progress_};
        std::vector<std::uint64_t> signal_values{ticket};
        if (fence) {
            signals.push_back(fence);
            signal_values.push_back(value);
        }
        const std::vector<VkPipelineStageFlags> stages(waits_.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        VkTimelineSemaphoreSubmitInfo timeline{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
        timeline.waitSemaphoreValueCount = std::uint32_t(wait_values_.size());
        timeline.pWaitSemaphoreValues = wait_values_.data();
        timeline.signalSemaphoreValueCount = std::uint32_t(signal_values.size());
        timeline.pSignalSemaphoreValues = signal_values.data();
        VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, &timeline};
        submit.waitSemaphoreCount = std::uint32_t(waits_.size());
        submit.pWaitSemaphores = waits_.data();
        submit.pWaitDstStageMask = stages.data();
        submit.commandBufferCount = command_buffer ? 1 : 0;
        submit.pCommandBuffers = &command_buffer;
        submit.signalSemaphoreCount = std::uint32_t(signals.size());
        submit.pSignalSemaphores = signals.data();
        bool ok;
        {
            std::lock_guard lock(context_.submit_mutex());
            ok = context_.vk.vkQueueSubmit(queue_, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS;
        }
        if (ok) {
            submitted_ = ticket;
            waits_.clear();
            wait_values_.clear();
        }
        return ok;
    }

    VulkanContext& context_;
    VkQueue queue_;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkSemaphore progress_ = VK_NULL_HANDLE;  // our own timeline: which command buffers are done
    std::uint64_t submitted_ = 0;
    std::vector<BufferSlot> buffers_;
    std::vector<VkSemaphore> waits_;
    std::vector<std::uint64_t> wait_values_;
    bool ok_ = false;
};

} // namespace recity
