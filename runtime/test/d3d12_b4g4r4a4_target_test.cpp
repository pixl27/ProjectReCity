// DXGI_FORMAT_B4G4R4A4_UNORM textures with D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET or ALLOW_UNORDERED_ACCESS on
// Vulkan GPUs whose VK_FORMAT_A4R4G4B4_UNORM_PACK16 cannot be a colour attachment or storage image (NVIDIA: sampled
// only): the texture is an R8G8B8A8_UNORM image, which holds every 4-bit value exactly (nibble n becomes n * 17, the
// same normalized n / 15), and the pipelines that target it and its views follow the image's format.
//
// Exercises:
//   1. GetResourceAllocationInfo and CreateCommittedResource for a 2560x1440 render-target + UAV texture (the shape a
//      title's boot asks for; it was UINT64_MAX before) and a small one
//   2. ClearRenderTargetView through the B4G4R4A4 render-target view, whole view and a rectangle, read back as RGBA8
//      texels (R, G, B, A = nibble n -> n * 17)
//   3. The UAV (an explicit B4G4R4A4 view) and SRV T#s name GFX10's 8_8_8_8_UNORM format, the image's own, not 4_4_4_4
// On a GPU where A4R4G4B4 has both native colour-attachment and storage support nothing is emulated and the test
// exits 77.
//
// Synthetic data only; no game files. Set RECITY_VK_VALIDATION=1 to run under VK_LAYER_KHRONOS_validation.
#include "vk_test_device.h"
#include "../shims/d3d12_com.h"
#include "../src/gfx10_descriptors.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace {

namespace g = recity::gfx10;

template<class T>
struct Ref {
    T* p = nullptr;
    ~Ref() { reset(); }
    void reset() {
        if (p) p->Release();
        p = nullptr;
    }
    T* operator->() const { return p; }
};

D3D12_RESOURCE_DESC tex_desc(UINT64 width, UINT height, D3D12_RESOURCE_FLAGS flags, UINT samples = 1) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_B4G4R4A4_UNORM;
    d.SampleDesc = {samples, 0};
    d.Flags = flags;
    return d;
}

D3D12_RESOURCE_DESC buf_desc(UINT64 bytes) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    return b;
}

// GFX10 T# word 1 bits 20..28: the FORMAT field.
std::uint32_t tsharp_format(const void* descriptor) {
    std::uint32_t words[8] = {};
    std::memcpy(words, descriptor, sizeof(words));
    return (words[1] >> 20) & 0x1ff;
}

}  // namespace

int main() {
    vktest::Device d;
    const auto status = d.initialize();
    if (status == vktest::DeviceStatus::unavailable) return 77;
    if (status != vktest::DeviceStatus::ready) return 1;

    const auto format_props = d.instance_fn<PFN_vkGetPhysicalDeviceFormatProperties>(
        "vkGetPhysicalDeviceFormatProperties");
    VkFormatProperties native4444{};
    format_props(d.physical, VK_FORMAT_A4R4G4B4_UNORM_PACK16, &native4444);
    constexpr VkFormatFeatureFlags kRenderStore =
        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    if ((native4444.optimalTilingFeatures & kRenderStore) == kRenderStore) {
        std::printf("A4R4G4B4 renders and stores natively on this GPU: nothing is emulated, skipping\n");
        return 77;
    }
    VkFormatProperties rgba8{};
    format_props(d.physical, VK_FORMAT_R8G8B8A8_UNORM, &rgba8);
    constexpr VkFormatFeatureFlags kRgba8Features = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                                    VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                                                    VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    if ((rgba8.optimalTilingFeatures & kRgba8Features) != kRgba8Features) {
        std::printf("R8G8B8A8_UNORM sampling/attachment/storage missing on this GPU, skipping\n");
        return 77;
    }

    rt::d3d12::VulkanDeviceInfo info{};
    info.get_instance_proc = d.instance_proc;
    info.instance = d.instance;
    info.physical = d.physical;
    info.device = d.device;
    info.queue = d.queue;
    info.queue_family = d.family;
    info.bindless = d.bindless;
    info.bindless_partially_bound = d.partially_bound;
    info.image_view_min_lod = d.image_view_min_lod;
    info.host_image_copy = d.host_image_copy;
    Ref<ID3D12Device> device;
    EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&device.p))));

    constexpr auto kTargetUav = static_cast<D3D12_RESOURCE_FLAGS>(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                                                   D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const D3D12_HEAP_PROPERTIES def_heap{D3D12_HEAP_TYPE_DEFAULT};

    // 1. The boot's shape: a size (RGBA8: four bytes a texel) and a resource.
    const auto big = tex_desc(2560, 1440, kTargetUav);
    const auto big_info = device->GetResourceAllocationInfo(0, 1, &big);
    EXPECT(big_info.SizeInBytes != UINT64_MAX && big_info.SizeInBytes >= 2560ull * 1440 * 4);
    Ref<ID3D12Resource> big_tex;
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&def_heap, D3D12_HEAP_FLAG_NONE, &big, D3D12_RESOURCE_STATE_COMMON,
                                                     nullptr, IID_PPV_ARGS(&big_tex.p))));
    EXPECT(big_tex->GetDesc().Format == DXGI_FORMAT_B4G4R4A4_UNORM && big_tex->GetDesc().Flags == kTargetUav);

    // 2. Clears through the render-target view, read back as RGBA8 texels.
    constexpr UINT kW = 64, kH = 32, kPitch = kW * 4;
    const auto target_desc = tex_desc(kW, kH, kTargetUav);
    Ref<ID3D12Resource> tex, readback;
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&def_heap, D3D12_HEAP_FLAG_NONE, &target_desc,
                                                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                     IID_PPV_ARGS(&tex.p))));
    const D3D12_HEAP_PROPERTIES rb_heap{D3D12_HEAP_TYPE_READBACK};
    const auto rb_desc = buf_desc(UINT64(kPitch) * kH);
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&readback.p))));

    Ref<ID3D12DescriptorHeap> rtv_heap, cpu_heap;
    const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    const D3D12_DESCRIPTOR_HEAP_DESC cpu_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    EXPECT(SUCCEEDED(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heap.p))));
    EXPECT(SUCCEEDED(device->CreateDescriptorHeap(&cpu_desc, IID_PPV_ARGS(&cpu_heap.p))));
    const auto rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(tex.p, nullptr, rtv);

    // 3. The UAV (explicit B4G4R4A4 view) and SRV T#s name the image's own GFX10 format, 8_8_8_8_UNORM.
    const auto uav_handle = cpu_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_CPU_DESCRIPTOR_HANDLE srv_handle = uav_handle;
    srv_handle.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = DXGI_FORMAT_B4G4R4A4_UNORM;
    uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(tex.p, nullptr, &uav, uav_handle);
    device->CreateShaderResourceView(tex.p, nullptr, srv_handle);
    const std::uint32_t expected_code = g::format_from_vulkan(VK_FORMAT_R8G8B8A8_UNORM);
    EXPECT(expected_code != 0 && expected_code != g::format_from_vulkan(VK_FORMAT_A4R4G4B4_UNORM_PACK16));
    EXPECT(tsharp_format(reinterpret_cast<const void*>(uav_handle.ptr)) == expected_code);
    EXPECT(tsharp_format(reinterpret_cast<const void*>(srv_handle.ptr)) == expected_code);

    Ref<ID3D12CommandQueue> queue;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    EXPECT(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue.p))));
    Ref<ID3D12CommandAllocator> alloc;
    EXPECT(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc.p))));
    Ref<ID3D12GraphicsCommandList> list;
    EXPECT(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.p, nullptr,
                                               IID_PPV_ARGS(&list.p))));
    Ref<ID3D12Fence> fence;
    EXPECT(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.p))));

    const FLOAT red[4] = {1, 0, 0, 1};
    const FLOAT mixed[4] = {8.0f / 15.0f, 4.0f / 15.0f, 2.0f / 15.0f, 1.0f};
    const D3D12_RECT rect{8, 4, 24, 12};
    list->ClearRenderTargetView(rtv, red, 0, nullptr);
    list->ClearRenderTargetView(rtv, mixed, 1, &rect);
    const auto to_src = transition(tex.p, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->ResourceBarrier(1, &to_src);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.p, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = {0, {DXGI_FORMAT_B4G4R4A4_UNORM, kW, kH, 1, kPitch}};
    D3D12_TEXTURE_COPY_LOCATION src{tex.p, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    src.SubresourceIndex = 0;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    EXPECT(SUCCEEDED(list->Close()));
    ID3D12CommandList* lists[] = {list.p};
    queue->ExecuteCommandLists(1, lists);
    EXPECT(rt::d3d12::last_execute_result(queue.p) == recity::ReplayResult::success);
    EXPECT(SUCCEEDED(queue->Signal(fence.p, 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)));

    // Nibble n of a cleared channel becomes the byte n * 17: 1.0 -> 255, 8/15 -> 136, 4/15 -> 68, 2/15 -> 34.
    const std::uint8_t red_texel[4] = {255, 0, 0, 255};
    const std::uint8_t mixed_texel[4] = {136, 68, 34, 255};
    void* mapped = nullptr;
    EXPECT(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
    unsigned wrong = 0;
    for (UINT y = 0; y < kH; ++y) {
        for (UINT x = 0; x < kW; ++x) {
            std::uint8_t texel[4] = {};
            std::memcpy(texel, static_cast<const std::uint8_t*>(mapped) + y * kPitch + x * 4, sizeof(texel));
            const bool inside = x >= UINT(rect.left) && x < UINT(rect.right) && y >= UINT(rect.top) &&
                                y < UINT(rect.bottom);
            const std::uint8_t* const want = inside ? mixed_texel : red_texel;
            if (std::memcmp(texel, want, sizeof(texel)) != 0 && wrong++ < 4)
                std::fprintf(stderr, "texel (%u, %u) = %u,%u,%u,%u, want %u,%u,%u,%u\n", x, y, texel[0], texel[1],
                             texel[2], texel[3], want[0], want[1], want[2], want[3]);
        }
    }
    readback->Unmap(0, nullptr);
    EXPECT(wrong == 0);

    readback.reset();
    tex.reset();
    big_tex.reset();
    list.reset();
    alloc.reset();
    queue.reset();
    fence.reset();
    rtv_heap.reset();
    cpu_heap.reset();
    device.reset();
    if (d.validation_errors()) {
        std::fprintf(stderr, "%u Vulkan validation errors\n", d.validation_errors());
        return 1;
    }
    std::printf("d3d12_b4g4r4a4_target_test: OK (RGBA8 image, B4G4R4A4 render-target clears %ux%u matched, "
                "UAV/SRV T# format %u, 0 validation errors)\n", kW, kH, static_cast<unsigned>(expected_code));
    return 0;
}
