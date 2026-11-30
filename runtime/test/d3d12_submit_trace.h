#pragma once

#include <vulkan/vulkan.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

// The Vulkan test device and its D3D12 proxy submit synchronously on this thread.
// Override only the proxy's proc lookup, for the lifetime of one test run.
class QuadSubmitTrace {
public:
    QuadSubmitTrace(PFN_vkGetInstanceProcAddr instance, PFN_vkGetDeviceProcAddr device)
        : previous_(active_), instance_(instance), device_(device) {
        active_ = this;
    }
    ~QuadSubmitTrace() { active_ = previous_; }
    QuadSubmitTrace(const QuadSubmitTrace&) = delete;
    QuadSubmitTrace& operator=(const QuadSubmitTrace&) = delete;

    PFN_vkGetInstanceProcAddr instance_proc() const { return get_instance_proc; }

    bool check_handoffs(std::size_t draws) const {
        if (invalid_) return failure("could not capture a successful timeline submit");
        if (draws < 2 || draws > records_.size() / 2)
            return failure("invalid draw count");
        // Setup can submit before this suffix. Each draw is one command-buffer submit.
        // Queue::Signal is an empty submit with a per-queue progress signal followed by
        // the external fence. Both external fences are created with initial value zero.
        const std::size_t suffix = 2 * draws;
        if (count_ < suffix) return failure("missing draw or signal submits");
        const auto* trace = records_.data() + count_ - suffix;
        if (trace[0].host_waits != trace[suffix - 1].host_waits)
            return failure("Vulkan host wait between the first draw and the final signal");
        const auto q0_progress = trace[0].progress;
        const auto q1_progress = trace[2].progress;
        const auto q0_fence = trace[1].signal.semaphore;
        const auto q1_fence = trace[3].signal.semaphore;
        if (q0_progress == q1_progress || q0_fence == q1_fence)
            return failure("expected distinct progress semaphores and fences for Q0 and Q1");

        for (std::size_t i = 0; i < draws; ++i) {
            const auto progress = i % 2 == 0 ? q0_progress : q1_progress;
            const auto fence = i % 2 == 0 ? q0_fence : q1_fence;
            const auto& draw = trace[2 * i];
            const auto& signal = trace[2 * i + 1];
            if (draw.commands != 1 || draw.progress != progress || draw.signals != 1 || draw.waits != (i != 0))
                return failure("unexpected draw submit", i + 1);
            if (signal.commands != 0 || signal.progress != progress || signal.signals != 2 || signal.waits != 0 ||
                signal.signal.semaphore != fence || signal.signal.value != i / 2 + 1)
                return failure("unexpected fence signal submit", i + 1);
            if (i != 0 && (draw.wait != trace[2 * i - 1].signal ||
                           !(draw.wait_stages & VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)))
                return failure("draw did not wait on the preceding fence semaphore/value at ALL_COMMANDS", i + 1);
        }
        for (std::size_t i = 1; i < draws; ++i)
            std::printf("Vulkan submit verified Q%zu Signal -> Q%zu Wait for draw %zu, timeline value %llu\n",
                        (i - 1) % 2, i % 2, i + 1,
                        static_cast<unsigned long long>(trace[2 * i].wait.value));
        std::puts("Vulkan trace: no host semaphore, queue-idle or device-idle waits between first draw and final signal");
        return true;
    }

private:
    struct FencePoint {
        VkSemaphore semaphore = VK_NULL_HANDLE;
        std::uint64_t value = 0;
        bool operator==(const FencePoint&) const = default;
    };

    struct Record {
        std::size_t host_waits = 0;
        std::uint32_t commands = 0;
        std::uint32_t waits = 0;
        std::uint32_t signals = 0;
        VkSemaphore progress = VK_NULL_HANDLE;
        FencePoint wait;
        FencePoint signal;
        VkPipelineStageFlags wait_stages = 0;
    };

    static bool failure(const char* reason, std::size_t draw = 0) {
        if (draw)
            std::fprintf(stderr, "Vulkan submit trace draw %zu: %s\n", draw, reason);
        else
            std::fprintf(stderr, "Vulkan submit trace: %s\n", reason);
        return false;
    }

    static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_instance_proc(VkInstance instance, const char* name) {
        if (std::strcmp(name, "vkGetDeviceProcAddr") == 0)
            return reinterpret_cast<PFN_vkVoidFunction>(get_device_proc);
        return active_->instance_(instance, name);
    }

    static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_device_proc(VkDevice device, const char* name) {
        const auto proc = active_->device_(device, name);
        if (proc && std::strcmp(name, "vkQueueSubmit") == 0) {
            active_->submit_ = reinterpret_cast<PFN_vkQueueSubmit>(proc);
            return reinterpret_cast<PFN_vkVoidFunction>(queue_submit);
        }
        if (proc && std::strcmp(name, "vkWaitSemaphores") == 0) {
            active_->semaphore_wait_ = reinterpret_cast<PFN_vkWaitSemaphores>(proc);
            return reinterpret_cast<PFN_vkVoidFunction>(wait_semaphores);
        }
        if (proc && std::strcmp(name, "vkQueueWaitIdle") == 0) {
            active_->queue_idle_ = reinterpret_cast<PFN_vkQueueWaitIdle>(proc);
            return reinterpret_cast<PFN_vkVoidFunction>(queue_idle);
        }
        if (proc && std::strcmp(name, "vkDeviceWaitIdle") == 0) {
            active_->device_idle_ = reinterpret_cast<PFN_vkDeviceWaitIdle>(proc);
            return reinterpret_cast<PFN_vkVoidFunction>(device_idle);
        }
        return proc;
    }

    static VKAPI_ATTR VkResult VKAPI_CALL wait_semaphores(VkDevice device, const VkSemaphoreWaitInfo* info, std::uint64_t timeout) {
        ++active_->host_waits_;
        return active_->semaphore_wait_(device, info, timeout);
    }
    static VKAPI_ATTR VkResult VKAPI_CALL queue_idle(VkQueue queue) {
        ++active_->host_waits_;
        return active_->queue_idle_(queue);
    }
    static VKAPI_ATTR VkResult VKAPI_CALL device_idle(VkDevice device) {
        ++active_->host_waits_;
        return active_->device_idle_(device);
    }

    static VKAPI_ATTR VkResult VKAPI_CALL queue_submit(VkQueue queue, std::uint32_t count,
                                                       const VkSubmitInfo* infos, VkFence fence) {
        auto& trace = *active_;
        const auto result = trace.submit_(queue, count, infos, fence);
        if (result != VK_SUCCESS) {
            std::fprintf(stderr, "Vulkan submit trace: vkQueueSubmit returned %d\n", static_cast<int>(result));
            trace.invalid_ = true;
        } else {
            for (std::uint32_t i = 0; i < count; ++i) trace.capture(infos[i]);
        }
        return result;
    }

    void capture(const VkSubmitInfo& info) {
        const auto* chain = static_cast<const VkBaseInStructure*>(info.pNext);
        while (chain && chain->sType != VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) chain = chain->pNext;
        const auto* timeline = reinterpret_cast<const VkTimelineSemaphoreSubmitInfo*>(chain);
        if (count_ == records_.size() || !timeline || info.signalSemaphoreCount == 0 ||
            timeline->signalSemaphoreValueCount != info.signalSemaphoreCount ||
            timeline->waitSemaphoreValueCount != info.waitSemaphoreCount) {
            invalid_ = true;
            return;
        }
        auto& record = records_[count_++];
        record.host_waits = host_waits_;
        record.commands = info.commandBufferCount;
        record.waits = info.waitSemaphoreCount;
        record.signals = info.signalSemaphoreCount;
        record.progress = info.pSignalSemaphores[0];
        if (record.waits == 1) {
            record.wait = {info.pWaitSemaphores[0], timeline->pWaitSemaphoreValues[0]};
            record.wait_stages = info.pWaitDstStageMask[0];
        }
        if (record.signals == 2) record.signal = {info.pSignalSemaphores[1], timeline->pSignalSemaphoreValues[1]};
    }

    static inline thread_local QuadSubmitTrace* active_ = nullptr;
    QuadSubmitTrace* previous_;
    PFN_vkGetInstanceProcAddr instance_;
    PFN_vkGetDeviceProcAddr device_;
    PFN_vkQueueSubmit submit_ = nullptr;
    PFN_vkWaitSemaphores semaphore_wait_ = nullptr;
    PFN_vkQueueWaitIdle queue_idle_ = nullptr;
    PFN_vkDeviceWaitIdle device_idle_ = nullptr;
    std::size_t host_waits_ = 0;
    std::array<Record, 32> records_{};
    std::size_t count_ = 0;
    bool invalid_ = false;
};
