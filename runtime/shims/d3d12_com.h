// D3D12 COM objects over the Vulkan backend (src/vulkan_backend.h): command allocator, graphics command list,
// command queue and fence. Their vtables are the Windows SDK's (ID3D12GraphicsCommandList8, ID3D12CommandQueue,
// ID3D12CommandAllocator, ID3D12Fence1); every method not implemented here is a generated stub that reports its
// name once (tools/gen_d3d12_stubs.py). The Xbox-specific slots measured for the device do not apply to these
// interfaces as far as is known; docs/d3d12_vulkan.md section 3.1 lists what is still unverified.
//
// Contracts with the rest of the layer (the device proxy that will hand these objects out):
// - an ID3D12Resource's recity::ResourceId is its pointer value; the device registers it with the VulkanContext;
// - so is an ID3D12QueryHeap's recity::QueryHeapId, registered with its VkQueryPool;
// - the CPU handle of an RTV or DSV points at a recity::TargetView in the device's descriptor heap.
#pragma once

#include <windows.h>
#include <d3d12.h>
#include <vector>

#include "../src/vulkan_backend.h"

namespace rt::d3d12 {

// `device` (optional) is what the object's GetDevice returns; the object holds a reference to it.
HRESULT create_command_queue(recity::VulkanContext& context, VkQueue queue, std::uint32_t queue_family,
                             const D3D12_COMMAND_QUEUE_DESC& desc, REFIID riid, void** out,
                             IUnknown* device = nullptr);
HRESULT create_command_allocator(D3D12_COMMAND_LIST_TYPE type, REFIID riid, void** out, IUnknown* device = nullptr);
HRESULT create_command_list(D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* allocator, REFIID riid,
                            void** out, IUnknown* device = nullptr, ID3D12PipelineState* state = nullptr);
HRESULT create_fence(recity::VulkanContext& context, UINT64 initial_value, D3D12_FENCE_FLAGS flags, REFIID riid,
                     void** out, IUnknown* device = nullptr);

// The Vulkan objects a D3D12 device runs on. Vulkan 1.3 with dynamicRendering, synchronization2, timelineSemaphore
// and (when separate_depth_stencil_layouts is set) separateDepthStencilLayouts enabled.
struct VulkanDeviceInfo {
    PFN_vkGetInstanceProcAddr get_instance_proc = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;  // a graphics queue; every D3D12 queue of the device submits to it
    std::uint32_t queue_family = 0;
    bool separate_depth_stencil_layouts = true;
    std::uint32_t max_push_constants_size = 0;
    bool push_constants_need_fallback = false;
    // Enabled: runtimeDescriptorArray, the dynamic indexing of sampled- and storage-image arrays, and update after
    // bind for sampled images, storage images and storage buffers. The device then keeps the bindless set 0 of
    // the translated shaders (docs section 3.4), and texture views and samplers are put in it as they are
    // created. bindless_partially_bound: descriptorBindingPartiallyBound is enabled as well.
    bool bindless = false;
    bool bindless_partially_bound = false;
    // samplerAnisotropy and samplerMirrorClampToEdge enabled; without them such samplers are approximated.
    bool sampler_anisotropy = false;
    bool sampler_mirror_clamp_to_edge = false;
    // VK_EXT_conditional_rendering (with its conditionalRendering feature) is enabled: SetPredication works, and
    // buffers are created with VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT. Without it a predicated list is
    // rejected at ExecuteCommandLists.
    bool conditional_rendering = false;
    // VK_EXT_host_image_copy and its hostImageCopy feature are enabled on `device`: WriteToSubresource and
    // ReadFromSubresource on textures in CPU-visible heaps copy on the CPU instead of through a staging submit.
    bool host_image_copy = false;
    // The caller enabled textureCompressionBC on this logical device.
    bool texture_compression_bc = false;
    // Optional device features the caller enabled. Without occlusionQueryPrecise, D3D12_QUERY_TYPE_OCCLUSION counts
    // are only zero or non-zero; without pipelineStatisticsQuery, pipeline-statistics query heaps are refused.
    bool occlusion_query_precise = false;
    bool pipeline_statistics_query = false;
    // VK_EXT_image_view_min_lod and its minLod feature are enabled on the logical device.
    bool image_view_min_lod = false;
    // The caller enabled robustBufferAccess2 on this logical device (indexed fetches from a strided VBV).
    bool robust_buffer_access2 = false;
    // bufferDeviceAddress and shaderInt64 were enabled together with bindless descriptor indexing.
    bool graphics_descriptor_tables = false;
};

// A Vulkan-backed ID3D12Device (PC ABI, up to ID3D12Device11) on caller-owned Vulkan objects, which must outlive
// the device and every object it created. Wrap it in rt::d3d12_xs::create_device_proxy for the Xbox ABI.
HRESULT create_vulkan_device(const VulkanDeviceInfo& info, REFIID riid, void** out);

// The same, on a Vulkan instance and device of its own (destroyed with the D3D12 device). Picks the first discrete
// GPU with the features above. RECITY_VK_VALIDATION=1 enables VK_LAYER_KHRONOS_validation.
HRESULT create_vulkan_device_standalone(REFIID riid, void** out);

// Borrow the Vulkan layout while the ReCity root-signature object is alive.
VkPipelineLayout root_signature_pipeline_layout(ID3D12RootSignature* signature);

// A host-side envelope for offline translated SPIR-V. Its words are contiguous and contain no pointers.
// In the version-2 host envelope the producer explicitly requests guest heap bases in
// s[28:29] (resource, bit 0) and s[30:31] (sampler, bit 1). Retail shader ABI is separate.
inline constexpr UINT kDirectResourceSgpr = 28, kDirectSamplerSgpr = 30;
std::vector<std::uint32_t> translated_shader_blob(const std::vector<std::uint32_t>& words, VkShaderStageFlagBits stage,
                                                  UINT direct_heaps = 0);
bool graphics_pipeline_binding(ID3D12PipelineState* state, IUnknown* device, VkPipeline& pipeline,
                               ID3D12RootSignature*& root, UINT& vertex_fetch_bytes, bool& robust_vertex_fetch,
                               UINT& required_tables, UINT& direct_heaps);
bool graphics_root_constant_range(ID3D12RootSignature* root, UINT parameter, UINT& first_word, UINT& word_count);
inline constexpr UINT kDescriptorSize = 32;

struct GraphicsRootTable {
    UINT first_word;
    D3D12_DESCRIPTOR_HEAP_TYPE heap_type;
    UINT descriptors;
};
bool graphics_root_table(ID3D12RootSignature* root, UINT parameter, GraphicsRootTable& table);
struct GraphicsDescriptorHeap {
    D3D12_DESCRIPTOR_HEAP_TYPE type{};
    UINT64 start = 0, size = 0;
    VkDeviceAddress arena_base = 0;
    VkDescriptorSet set = VK_NULL_HANDLE;
};
bool graphics_descriptor_heap(ID3D12DescriptorHeap* heap, IUnknown* device, GraphicsDescriptorHeap& binding);

// Tells a device from create_vulkan_device* that `outer` (the Xbox-ABI proxy that owns it) is what its children's
// GetDevice must return. No reference is taken: the outer object owns the device.
void set_device_outer(ID3D12Device* device, IUnknown* outer);

// The VkImage behind a texture created by such a device, or VK_NULL_HANDLE. For tests and the swapchain.
VkImage vulkan_image(ID3D12Resource* resource);

// The property flags of the Vulkan memory type behind a resource created by such a device, or 0. For tests.
VkMemoryPropertyFlags vulkan_memory_flags(ID3D12Resource* resource);

// Whether both resources use the requested typed, non-integer colour format for a regional average resolve.
bool color_resolve_format_matches(DXGI_FORMAT format, ID3D12Resource* dst, ID3D12Resource* src);

// The maxPushConstantsSize in bytes of the Vulkan physical device behind `device`, or 0 if not a Vulkan device.
std::uint32_t device_max_push_constants_size(ID3D12Device* device);

// True when `device`'s Vulkan physical device has maxPushConstantsSize < 144 bytes, requiring
// the uniform-buffer fallback for the 16-byte tail (heap/code base).
bool device_push_constants_need_fallback(ID3D12Device* device);

// True when `device` puts upload-heap buffers in DEVICE_LOCAL | HOST_VISIBLE memory: its GPU has Resizable BAR and
// RECITY_UPLOAD_SYSMEM is not set (D3D-96).
bool device_upload_in_vram(ID3D12Device* device);

// The bindless set 0 a device with VulkanDeviceInfo::bindless keeps (vulkan_bindless.h), and its layout: what a
// pipeline whose shader declares set-0 bindings is created with and binds. Null without such a set. The set is
// brought up to date at every ExecuteCommandLists.
VkDescriptorSet bindless_set(ID3D12Device* device);
VkDescriptorSetLayout bindless_set_layout(ID3D12Device* device);

// ExecuteCommandLists returns void; this is what the last call on the queue did.
recity::ReplayResult last_execute_result(ID3D12CommandQueue* queue);

// The front/back stencil references last recorded by ID3D12GraphicsCommandList8::OMSetFrontAndBackStencilRef on
// `list`. The values are kept for the future pipeline path, which is what would apply them. False when `list` is
// not one of this module's command lists.
bool front_back_stencil_ref(ID3D12GraphicsCommandList8* list, UINT& front, UINT& back);

inline recity::ResourceId resource_id(const ID3D12Resource* resource) {
    return reinterpret_cast<recity::ResourceId>(resource);
}

// A query heap's ID in the command-list IR and the VulkanContext: its pointer value, as for resources.
inline recity::QueryHeapId query_heap_id(const ID3D12QueryHeap* heap) {
    return reinterpret_cast<recity::QueryHeapId>(heap);
}

}  // namespace rt::d3d12
