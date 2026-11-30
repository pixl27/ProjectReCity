#pragma once

#include <vulkan/vulkan.h>

#include <cstring>
#include <span>
#include <vector>

namespace recity {

// Set up the optional device feature shared by the production device and the GPU test device.
// Plain robustBufferAccess can fetch other data from the backing buffer outside a bound vertex view.
inline bool enable_robust_buffer_access2(VkPhysicalDevice gpu, PFN_vkGetPhysicalDeviceFeatures2 get_features,
                                         PFN_vkGetPhysicalDeviceProperties2 get_properties,
                                         std::span<const VkExtensionProperties> available, bool storage_update_after_bind,
                                         VkPhysicalDeviceRobustness2FeaturesEXT& robust, VkPhysicalDeviceFeatures& core,
                                         VkPhysicalDeviceVulkan13Features& chain, std::vector<const char*>& extensions) {
    const char* name = nullptr;
    for (const auto& ext : available) {
        if (std::strcmp(ext.extensionName, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME) == 0)
            name = VK_EXT_ROBUSTNESS_2_EXTENSION_NAME;
        if (std::strcmp(ext.extensionName, "VK_KHR_robustness2") == 0) {
            name = "VK_KHR_robustness2"; // same feature structure as the EXT version
            break;
        }
    }
    if (!name) return false;
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &robust};
    get_features(gpu, &features);
    if (!features.features.robustBufferAccess || !robust.robustBufferAccess2) return false;
    if (storage_update_after_bind) {
        VkPhysicalDeviceVulkan12Properties limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &limits};
        get_properties(gpu, &properties);
        if (!limits.robustBufferAccessUpdateAfterBind) return false;
    }
    robust = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, chain.pNext};
    robust.robustBufferAccess2 = VK_TRUE;
    core.robustBufferAccess = VK_TRUE;
    chain.pNext = &robust;
    extensions.push_back(name);
    return true;
}

} // namespace recity
