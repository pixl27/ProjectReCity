#include "vk_context.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "bda_read.spv.h"    // const uint32_t bda_read_spv[] (glslangValidator --vn)
#include "bda_write.spv.h"   // const uint32_t bda_write_spv[]

namespace recity::memprobe {

namespace {

struct Push {                                        // = le bloc push_constant des deux shaders (std430, 40 octets)
    std::uint64_t address;
    std::uint64_t result;
    std::uint64_t seed;
    std::uint64_t first_word;
    std::uint32_t words;
    std::uint32_t pad;
};
static_assert(sizeof(Push) == 40);

constexpr std::uint32_t kLocalSize = 256;

bool has_extension(const std::vector<VkExtensionProperties>& list, const char* name) {
    return std::any_of(list.begin(), list.end(),
                       [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
}

}  // namespace

const char* vk_result_name(VkResult r) {
    switch (r) {
    case VK_SUCCESS: return "VK_SUCCESS";
    case VK_TIMEOUT: return "VK_TIMEOUT";
    case VK_ERROR_OUT_OF_HOST_MEMORY: return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY: return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED: return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST: return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_FEATURE_NOT_PRESENT: return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INVALID_EXTERNAL_HANDLE: return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
    default: return "VkResult (autre)";
    }
}

std::unique_ptr<VkContext> VkContext::create(std::uint32_t gpu_index, std::string& error) {
    std::unique_ptr<VkContext> ctx(new VkContext());
    if (!ctx->init(gpu_index, error)) return nullptr;
    return ctx;
}

bool VkContext::init(std::uint32_t gpu_index, std::string& error) {
    loader_ = LoadLibraryW(L"vulkan-1.dll");
    if (!loader_) { error = "vulkan-1.dll introuvable"; return false; }
    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        reinterpret_cast<void*>(GetProcAddress(loader_, "vkGetInstanceProcAddr")));
    if (!vk.vkGetInstanceProcAddr) { error = "vkGetInstanceProcAddr absent"; return false; }
    vk.vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(vk.vkGetInstanceProcAddr(nullptr, "vkCreateInstance"));
    vk.vkEnumerateInstanceVersion = reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
        vk.vkGetInstanceProcAddr(nullptr, "vkEnumerateInstanceVersion"));
    std::uint32_t loader_version = VK_API_VERSION_1_0;
    if (vk.vkEnumerateInstanceVersion) vk.vkEnumerateInstanceVersion(&loader_version);
    if (!vk.vkCreateInstance || loader_version < VK_API_VERSION_1_3) { error = "chargeur Vulkan < 1.3"; return false; }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "vk_memory_probe";
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    if (vk.vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) { error = "vkCreateInstance"; return false; }
#define MEMPROBE_VK_LOAD_INSTANCE(name) \
    vk.name = reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(instance, #name));
    MEMPROBE_VK_INSTANCE_FNS(MEMPROBE_VK_LOAD_INSTANCE)
#undef MEMPROBE_VK_LOAD_INSTANCE

    std::uint32_t count = 0;
    vk.vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> gpus(count);
    vk.vkEnumeratePhysicalDevices(instance, &count, gpus.data());
    if (gpu_index >= count) { error = "--gpu hors des " + std::to_string(count) + " GPU"; return false; }
    physical = gpus[gpu_index];
    vk.vkGetPhysicalDeviceProperties(physical, &properties);
    vk.vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
    if (properties.apiVersion < VK_API_VERSION_1_3) { error = "GPU < Vulkan 1.3"; return false; }

    std::uint32_t ext_count = 0;
    vk.vkEnumerateDeviceExtensionProperties(physical, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> exts(ext_count);
    vk.vkEnumerateDeviceExtensionProperties(physical, nullptr, &ext_count, exts.data());
    caps.external_memory_host = has_extension(exts, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);

    // Limites : maintenance3/4 (cœur 1.1/1.3) et, seulement si l'extension existe, external_memory_host.
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT host_props{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceMaintenance4Properties m4{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES};
    VkPhysicalDeviceMaintenance3Properties m3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES, &m4};
    if (caps.external_memory_host) m4.pNext = &host_props;
    VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &m3};
    vk.vkGetPhysicalDeviceProperties2(physical, &props2);

    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12};
    vk.vkGetPhysicalDeviceFeatures2(physical, &f2);
    if (!f12.bufferDeviceAddress || !f2.features.shaderInt64) {
        error = "bufferDeviceAddress ou shaderInt64 absent";
        return false;
    }

    caps.device_name = properties.deviceName;
    caps.vendor_id = properties.vendorID;
    caps.device_id = properties.deviceID;
    caps.driver_version = properties.driverVersion;
    caps.api_version = properties.apiVersion;
    caps.min_imported_host_pointer_alignment = caps.external_memory_host ? host_props.minImportedHostPointerAlignment : 0;
    caps.sparse_binding = f2.features.sparseBinding == VK_TRUE;
    caps.sparse_residency_buffer = f2.features.sparseResidencyBuffer == VK_TRUE;
    caps.sparse_residency_aliased = f2.features.sparseResidencyAliased == VK_TRUE;
    caps.residency_non_resident_strict = properties.sparseProperties.residencyNonResidentStrict == VK_TRUE;
    caps.timeline_semaphore = f12.timelineSemaphore == VK_TRUE;
    caps.max_buffer_size = m4.maxBufferSize;
    caps.sparse_address_space_size = properties.limits.sparseAddressSpaceSize;
    caps.max_memory_allocation_size = m3.maxMemoryAllocationSize;
    caps.max_memory_allocation_count = properties.limits.maxMemoryAllocationCount;

    // File : calcul (donc transfert), avec SPARSE_BINDING de préférence quand le GPU le permet.
    std::uint32_t family_count = 0;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, nullptr);
    std::vector<VkQueueFamilyProperties> families(family_count);
    vk.vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families.data());
    std::optional<std::uint32_t> pick;
    for (std::uint32_t i = 0; i < family_count; ++i) {
        if (!(families[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) continue;
        const bool sparse = (families[i].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0;
        if (!pick || (sparse && caps.sparse_binding && !caps.queue_sparse)) {
            pick = i;
            caps.queue_sparse = sparse;
        }
    }
    if (!pick) { error = "aucune file de calcul"; return false; }
    queue_family = *pick;

    // Fonctionnalités activées : seulement ce que le GPU annonce.
    VkPhysicalDeviceVulkan12Features e12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    e12.bufferDeviceAddress = VK_TRUE;
    e12.timelineSemaphore = f12.timelineSemaphore;
    VkPhysicalDeviceFeatures2 e2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &e12};
    e2.features.shaderInt64 = VK_TRUE;
    e2.features.sparseBinding = f2.features.sparseBinding;
    e2.features.sparseResidencyBuffer = f2.features.sparseResidencyBuffer;
    e2.features.sparseResidencyAliased = f2.features.sparseResidencyAliased;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &priority;
    const char* enabled[] = {VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &e2};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = caps.external_memory_host ? 1u : 0u;
    dci.ppEnabledExtensionNames = enabled;
    if (vk.vkCreateDevice(physical, &dci, nullptr, &device) != VK_SUCCESS) { error = "vkCreateDevice"; return false; }
#define MEMPROBE_VK_LOAD_DEVICE(name) vk.name = reinterpret_cast<PFN_##name>(vk.vkGetDeviceProcAddr(device, #name));
    MEMPROBE_VK_DEVICE_FNS(MEMPROBE_VK_LOAD_DEVICE)
#undef MEMPROBE_VK_LOAD_DEVICE
    if (caps.external_memory_host)
        vk.vkGetMemoryHostPointerPropertiesEXT = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
            vk.vkGetDeviceProcAddr(device, "vkGetMemoryHostPointerPropertiesEXT"));
    vk.vkGetDeviceQueue(device, queue_family, 0, &queue);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = queue_family;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vk.vkCreateCommandPool(device, &pci, nullptr, &pool_) != VK_SUCCESS) { error = "vkCreateCommandPool"; return false; }
    cai.commandPool = pool_;
    if (vk.vkAllocateCommandBuffers(device, &cai, &cmd_) != VK_SUCCESS ||
        vk.vkCreateFence(device, &fci, nullptr, &fence_) != VK_SUCCESS) {
        error = "tampon de commandes ou fence";
        return false;
    }
    if (create_buffer(8, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, result_) !=
        VK_SUCCESS) {
        error = "buffer de résultat";
        return false;
    }
    return init_pipelines(error);
}

bool VkContext::init_pipelines(std::string& error) {
    VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    lci.pushConstantRangeCount = 1;
    lci.pPushConstantRanges = &range;
    if (vk.vkCreatePipelineLayout(device, &lci, nullptr, &layout_) != VK_SUCCESS) { error = "pipeline layout"; return false; }
    const auto make = [&](const std::uint32_t* code, std::size_t bytes, VkPipeline& out) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = bytes;
        smci.pCode = code;
        VkShaderModule module = VK_NULL_HANDLE;
        if (vk.vkCreateShaderModule(device, &smci, nullptr, &module) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpci.stage.module = module;
        cpci.stage.pName = "main";
        cpci.layout = layout_;
        const VkResult r = vk.vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &out);
        vk.vkDestroyShaderModule(device, module, nullptr);
        return r == VK_SUCCESS;
    };
    if (!make(bda_read_spv, sizeof(bda_read_spv), read_) || !make(bda_write_spv, sizeof(bda_write_spv), write_)) {
        error = "pipelines BDA";
        return false;
    }
    return true;
}

VkContext::~VkContext() {
    if (device) {
        vk.vkDeviceWaitIdle(device);
        destroy(result_);
        if (read_) vk.vkDestroyPipeline(device, read_, nullptr);
        if (write_) vk.vkDestroyPipeline(device, write_, nullptr);
        if (layout_) vk.vkDestroyPipelineLayout(device, layout_, nullptr);
        if (fence_) vk.vkDestroyFence(device, fence_, nullptr);
        if (pool_) vk.vkDestroyCommandPool(device, pool_, nullptr);
        vk.vkDestroyDevice(device, nullptr);
    }
    if (instance) vk.vkDestroyInstance(instance, nullptr);
    if (loader_) FreeLibrary(loader_);
}

std::optional<std::uint32_t> VkContext::find_memory_type(std::uint32_t bits, VkMemoryPropertyFlags required) const {
    for (std::uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memory_properties.memoryTypes[i].propertyFlags & required) == required) return i;
    return std::nullopt;
}

VkResult VkContext::create_buffer(VkDeviceSize size, VkMemoryPropertyFlags required, Buffer& out) {
    out = Buffer{};
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = kProbeUsage;
    VkResult r = vk.vkCreateBuffer(device, &bci, nullptr, &out.buffer);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req{};
    vk.vkGetBufferMemoryRequirements(device, out.buffer, &req);
    const auto type = find_memory_type(req.memoryTypeBits, required);
    if (!type) { destroy(out); return VK_ERROR_FEATURE_NOT_PRESENT; }
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = *type;
    if ((r = vk.vkAllocateMemory(device, &mai, nullptr, &out.memory)) != VK_SUCCESS ||
        (r = vk.vkBindBufferMemory(device, out.buffer, out.memory, 0)) != VK_SUCCESS) {
        destroy(out);
        return r;
    }
    out.size = size;
    out.memory_type = *type;
    VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    dai.buffer = out.buffer;
    out.address = vk.vkGetBufferDeviceAddress(device, &dai);
    if (required & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
        if ((r = vk.vkMapMemory(device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped)) != VK_SUCCESS) {
            destroy(out);
            return r;
        }
    }
    return VK_SUCCESS;
}

VkResult VkContext::import_host_buffer(void* host, VkDeviceSize size, Buffer& out, std::uint32_t* host_type_bits) {
    out = Buffer{};
    if (!caps.external_memory_host || !vk.vkGetMemoryHostPointerPropertiesEXT) return VK_ERROR_EXTENSION_NOT_PRESENT;
    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    VkResult r = vk.vkGetMemoryHostPointerPropertiesEXT(device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                        host, &hpp);
    if (host_type_bits) *host_type_bits = hpp.memoryTypeBits;
    if (r != VK_SUCCESS) return r;
    if (hpp.memoryTypeBits == 0) return VK_ERROR_INVALID_EXTERNAL_HANDLE;

    VkExternalMemoryBufferCreateInfo ebci{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ebci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ebci};
    bci.size = size;
    bci.usage = kProbeUsage;
    if ((r = vk.vkCreateBuffer(device, &bci, nullptr, &out.buffer)) != VK_SUCCESS) return r;
    VkMemoryRequirements req{};
    vk.vkGetBufferMemoryRequirements(device, out.buffer, &req);
    const auto type = find_memory_type(hpp.memoryTypeBits & req.memoryTypeBits, 0);
    if (!type || req.size > size) { destroy(out); return VK_ERROR_INVALID_EXTERNAL_HANDLE; }
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkImportMemoryHostPointerInfoEXT import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, &flags};
    import.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    import.pHostPointer = host;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import};
    mai.allocationSize = size;
    mai.memoryTypeIndex = *type;
    if ((r = vk.vkAllocateMemory(device, &mai, nullptr, &out.memory)) != VK_SUCCESS ||
        (r = vk.vkBindBufferMemory(device, out.buffer, out.memory, 0)) != VK_SUCCESS) {
        destroy(out);
        return r;
    }
    out.size = size;
    out.memory_type = *type;
    VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    dai.buffer = out.buffer;
    out.address = vk.vkGetBufferDeviceAddress(device, &dai);
    return VK_SUCCESS;
}

void VkContext::destroy(Buffer& b) {
    if (b.mapped) vk.vkUnmapMemory(device, b.memory);
    if (b.buffer) vk.vkDestroyBuffer(device, b.buffer, nullptr);
    if (b.memory) vk.vkFreeMemory(device, b.memory, nullptr);
    b = Buffer{};
}

VkResult VkContext::submit(const std::function<void(VkCommandBuffer)>& record, std::uint64_t timeout_ns) {
    VkResult r = vk.vkResetCommandBuffer(cmd_, 0);
    if (r != VK_SUCCESS) return r;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if ((r = vk.vkBeginCommandBuffer(cmd_, &bi)) != VK_SUCCESS) return r;
    record(cmd_);
    // Tout ce que le GPU a écrit est visible de l'hôte après la fence.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vk.vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr,
                            0, nullptr);
    if ((r = vk.vkEndCommandBuffer(cmd_)) != VK_SUCCESS) return r;
    if ((r = vk.vkResetFences(device, 1, &fence_)) != VK_SUCCESS) return r;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    if ((r = vk.vkQueueSubmit(queue, 1, &si, fence_)) != VK_SUCCESS) return r;
    return vk.vkWaitForFences(device, 1, &fence_, VK_TRUE, timeout_ns);
}

VkResult VkContext::dispatch(VkPipeline pipeline, VkDeviceAddress address, VkDeviceSize bytes, std::uint64_t seed) {
    const std::uint64_t words = bytes / 8;
    const std::uint64_t max_groups = std::min<std::uint64_t>(properties.limits.maxComputeWorkGroupCount[0], 65535);
    const std::uint64_t chunk = max_groups * kLocalSize;
    return submit([&](VkCommandBuffer cmd) {
        vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        for (std::uint64_t first = 0; first < words; first += chunk) {
            const std::uint64_t n = std::min(chunk, words - first);
            const Push push{address, result_.address, seed, first, static_cast<std::uint32_t>(n), 0};
            vk.vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
            vk.vkCmdDispatch(cmd, static_cast<std::uint32_t>((n + kLocalSize - 1) / kLocalSize), 1, 1);
        }
    });
}

VkResult VkContext::bda_write(VkDeviceAddress address, VkDeviceSize bytes, std::uint64_t seed) {
    return dispatch(write_, address, bytes, seed);
}

VkResult VkContext::bda_read(VkDeviceAddress address, VkDeviceSize bytes, std::uint64_t seed, BdaCheck& out) {
    auto* result = static_cast<std::uint32_t*>(result_.mapped);
    result[0] = 0;
    result[1] = UINT32_MAX;
    const VkResult r = dispatch(read_, address, bytes, seed);
    out.mismatches = result[0];
    out.first_bad_word = result[1];
    return r;
}

VkResult VkContext::copy(VkBuffer src, VkBuffer dst, VkDeviceSize bytes, VkDeviceSize src_offset,
                         VkDeviceSize dst_offset) {
    return submit([&](VkCommandBuffer cmd) {
        const VkBufferCopy region{src_offset, dst_offset, bytes};
        vk.vkCmdCopyBuffer(cmd, src, dst, 1, &region);
    });
}

}  // namespace recity::memprobe
