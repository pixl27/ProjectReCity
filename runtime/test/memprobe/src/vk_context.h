#pragma once

// Un VkInstance + VkDevice neufs par processus enfant (un import refusé peut empoisonner l'instance : cahier, P-11).
// vulkan-1.dll est chargé dynamiquement (VK_NO_PROTOTYPES), comme le runtime : le CI Windows n'a que les en-têtes
// Vulkan, et sous Wine c'est winevulkan qui répond.

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <windows.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace recity::memprobe {

#define MEMPROBE_VK_INSTANCE_FNS(X)                                                                                    \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)                              \
    X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceFeatures2) X(vkGetPhysicalDeviceMemoryProperties)         \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice)            \
    X(vkGetDeviceProcAddr) X(vkGetPhysicalDeviceExternalBufferProperties)

#define MEMPROBE_VK_DEVICE_FNS(X)                                                                                      \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements)     \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory)                          \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory)                        \
    X(vkGetBufferDeviceAddress) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers)           \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkQueueSubmit) X(vkQueueBindSparse)      \
    X(vkQueueWaitIdle) X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences)                        \
    X(vkCreateSemaphore) X(vkDestroySemaphore) X(vkWaitSemaphores) X(vkCreateShaderModule)                           \
    X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateComputePipelines)        \
    X(vkDestroyPipeline) X(vkCmdBindPipeline) X(vkCmdPushConstants) X(vkCmdDispatch) X(vkCmdPipelineBarrier)         \
    X(vkCmdCopyBuffer) X(vkCmdCopyBufferToImage) X(vkCmdCopyImageToBuffer) X(vkCmdFillBuffer) X(vkDeviceWaitIdle)

struct VkFns {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkCreateInstance vkCreateInstance = nullptr;
    PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion = nullptr;
#define MEMPROBE_VK_DECLARE(name) PFN_##name name = nullptr;
    MEMPROBE_VK_INSTANCE_FNS(MEMPROBE_VK_DECLARE)
    MEMPROBE_VK_DEVICE_FNS(MEMPROBE_VK_DECLARE)
#undef MEMPROBE_VK_DECLARE
    PFN_vkGetMemoryHostPointerPropertiesEXT vkGetMemoryHostPointerPropertiesEXT = nullptr;   // si l'extension
};

// Ce que P-01 rapporte (ProbeLimits + plateforme).
struct Capabilities {
    std::string device_name;
    std::uint32_t vendor_id = 0, device_id = 0, driver_version = 0, api_version = 0;
    bool external_memory_host = false;
    VkDeviceSize min_imported_host_pointer_alignment = 0;
    bool sparse_binding = false, sparse_residency_buffer = false, sparse_residency_aliased = false;
    bool residency_non_resident_strict = false;
    bool timeline_semaphore = false;
    VkDeviceSize max_buffer_size = 0, sparse_address_space_size = 0, max_memory_allocation_size = 0;
    std::uint32_t max_memory_allocation_count = 0;
    bool queue_sparse = false;                       // la file retenue accepte vkQueueBindSparse
};

struct Buffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    VkDeviceAddress address = 0;
    void* mapped = nullptr;
    std::uint32_t memory_type = UINT32_MAX;
};

struct BdaCheck {
    std::uint32_t mismatches = 0;
    std::uint32_t first_bad_word = UINT32_MAX;       // mot absolu depuis l'adresse de base
};

class VkContext {
public:
    // nullptr + `error` si Vulkan 1.3, bufferDeviceAddress ou shaderInt64 manquent : le cas rend SETUP_ERROR.
    static std::unique_ptr<VkContext> create(std::uint32_t gpu_index, std::string& error);
    ~VkContext();
    VkContext(const VkContext&) = delete;
    VkContext& operator=(const VkContext&) = delete;

    VkFns vk;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    std::uint32_t queue_family = 0;
    VkPhysicalDeviceProperties properties{};
    VkPhysicalDeviceMemoryProperties memory_properties{};
    Capabilities caps;

    // Usages de tous les buffers des sondes.
    static constexpr VkBufferUsageFlags kProbeUsage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                      VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

    std::optional<std::uint32_t> find_memory_type(std::uint32_t bits, VkMemoryPropertyFlags required) const;
    // Buffer ordinaire (DEVICE_ADDRESS) ; mappé si `required` contient HOST_VISIBLE.
    VkResult create_buffer(VkDeviceSize size, VkMemoryPropertyFlags required, Buffer& out);
    // Buffer sur de la mémoire hôte importée (VK_EXT_external_memory_host). `host` et `size` alignés sur
    // minImportedHostPointerAlignment. VK_ERROR_INVALID_EXTERNAL_HANDLE si aucun type de mémoire ne convient.
    VkResult import_host_buffer(void* host, VkDeviceSize size, Buffer& out, std::uint32_t* host_type_bits = nullptr);
    void destroy(Buffer& b);

    // Enregistre `record` dans un tampon de commandes unique, soumet et attend la fence (délai en ns).
    VkResult submit(const std::function<void(VkCommandBuffer)>& record, std::uint64_t timeout_ns = 20'000'000'000ull);
    // Écrit / relit le motif par BDA (glsl/bda_write.comp, glsl/bda_read.comp). `bytes` multiple de 8.
    VkResult bda_write(VkDeviceAddress address, VkDeviceSize bytes, std::uint64_t seed);
    VkResult bda_read(VkDeviceAddress address, VkDeviceSize bytes, std::uint64_t seed, BdaCheck& out);
    VkResult copy(VkBuffer src, VkBuffer dst, VkDeviceSize bytes, VkDeviceSize src_offset = 0,
                  VkDeviceSize dst_offset = 0);

private:
    VkContext() = default;
    bool init(std::uint32_t gpu_index, std::string& error);
    bool init_pipelines(std::string& error);
    VkResult dispatch(VkPipeline pipeline, VkDeviceAddress address, VkDeviceSize bytes, std::uint64_t seed);

    HMODULE loader_ = nullptr;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline read_ = VK_NULL_HANDLE;
    VkPipeline write_ = VK_NULL_HANDLE;
    Buffer result_;                                  // { mismatches, first_bad } de bda_read, visible de l'hôte
};

const char* vk_result_name(VkResult r);

}  // namespace recity::memprobe
