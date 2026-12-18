// P-01 Capacités : extensions, fonctionnalités et limites. Ne crée aucune ressource. PASS dès que le VkDevice existe.
#include "cases.h"
#include "vk_context.h"

namespace recity::memprobe {

int case_p01(const ChildArgs&, VkContext* vk, CaseOutput& out) {
    const Capabilities& c = vk->caps;
    JsonWriter& v = out.values;
    v.field("device_name", c.device_name).field("vendor_id", c.vendor_id).field("device_id", c.device_id)
        .field("driver_version", c.driver_version).field("api_version", c.api_version)
        .field("external_memory_host", c.external_memory_host)
        .field("min_imported_host_pointer_alignment", c.min_imported_host_pointer_alignment)
        .field("sparse_binding", c.sparse_binding).field("sparse_residency_buffer", c.sparse_residency_buffer)
        .field("sparse_residency_aliased", c.sparse_residency_aliased)
        .field("residency_non_resident_strict", c.residency_non_resident_strict)
        .field("max_buffer_size", c.max_buffer_size).field("sparse_address_space_size", c.sparse_address_space_size)
        .field("max_memory_allocation_size", c.max_memory_allocation_size)
        .field("max_memory_allocation_count", c.max_memory_allocation_count).field("queue_sparse", c.queue_sparse);
    v.key("memory_heaps").begin_array();
    for (std::uint32_t i = 0; i < vk->memory_properties.memoryHeapCount; ++i) {
        const VkMemoryHeap& h = vk->memory_properties.memoryHeaps[i];
        v.begin_object().field("size", h.size)
            .field("device_local", (h.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0).end_object();
    }
    v.end_array();
    return exit_pass;
}

}  // namespace recity::memprobe
