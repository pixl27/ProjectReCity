// A typed R8G8B8A8 or B8G8R8A8 UNORM or SRGB texture takes render-target views in its sibling format: the console
// title renders a UNORM RTV into an SRGB texture. The texture is created with a mutable-format view list naming the
// sibling (as for a castable-format list), and CreateRenderTargetView accepts the pair. Clearing through each
// direction and reading the texels back proves the view format is the one the RTV asked for: a 0.5 linear clear is
// stored as about 188 (sRGB encoded) through an SRGB view and as about 128 through a UNORM view.
//
// Synthetic data only; no shaders or game files. Set RECITY_VK_VALIDATION=1 to run under the validation layers.
#include "vk_test_device.h"
#include "../shims/d3d12_com.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace {

template<class T>
struct Ref {
    T* p = nullptr;
    ~Ref() { if (p) p->Release(); }
    T* operator->() const { return p; }
};

D3D12_RESOURCE_DESC texture_desc(DXGI_FORMAT format, UINT64 width, UINT height) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = format;
    d.SampleDesc = {1, 0};
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    return d;
}

D3D12_RESOURCE_DESC buffer_desc(UINT64 bytes) {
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

// One 64x4 render target: clear it through an RTV in view_format and return the first texel.
int clear_one(ID3D12Device* device, DXGI_FORMAT resource_format, DXGI_FORMAT view_format, bool with_view_desc,
              std::uint8_t out[4]) {
    constexpr UINT kWidth = 64, kHeight = 4, kPitch = kWidth * 4;  // 256-byte row pitch (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT)
    const D3D12_HEAP_PROPERTIES def_heap{D3D12_HEAP_TYPE_DEFAULT};
    const auto desc = texture_desc(resource_format, kWidth, kHeight);
    Ref<ID3D12Resource> tex, readback;
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&def_heap, D3D12_HEAP_FLAG_NONE, &desc,
                                                     D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                     IID_PPV_ARGS(&tex.p))));
    const D3D12_HEAP_PROPERTIES rb_heap{D3D12_HEAP_TYPE_READBACK};
    const auto rb = buffer_desc(UINT64(kPitch) * kHeight);
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&readback.p))));

    Ref<ID3D12DescriptorHeap> heap;
    const D3D12_DESCRIPTOR_HEAP_DESC heap_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    EXPECT(SUCCEEDED(device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap.p))));
    const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC view{};
    view.Format = view_format;
    view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    view.Texture2D = {0, 0};
    device->CreateRenderTargetView(tex.p, with_view_desc ? &view : nullptr, rtv);

    Ref<ID3D12CommandQueue> queue;
    Ref<ID3D12CommandAllocator> alloc;
    Ref<ID3D12GraphicsCommandList> list;
    Ref<ID3D12Fence> fence;
    const D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT};
    EXPECT(SUCCEEDED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue.p))));
    EXPECT(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc.p))));
    EXPECT(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.p, nullptr,
                                               IID_PPV_ARGS(&list.p))));
    EXPECT(SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence.p))));

    const FLOAT colour[4] = {0.5f, 0.25f, 0.75f, 1.0f};
    list->ClearRenderTargetView(rtv, colour, 0, nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {tex.p, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET,
                          D3D12_RESOURCE_STATE_COPY_SOURCE};
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.p, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dst.PlacedFootprint = {0, {resource_format, kWidth, kHeight, 1, kPitch}};
    D3D12_TEXTURE_COPY_LOCATION src{tex.p, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    src.SubresourceIndex = 0;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    EXPECT(SUCCEEDED(list->Close()));
    ID3D12CommandList* lists[] = {list.p};
    queue->ExecuteCommandLists(1, lists);
    EXPECT(rt::d3d12::last_execute_result(queue.p) == recity::ReplayResult::success);
    EXPECT(SUCCEEDED(queue->Signal(fence.p, 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)));
    void* mapped = nullptr;
    EXPECT(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
    std::memcpy(out, mapped, 4);
    readback->Unmap(0, nullptr);
    return 0;
}

D3D12_RESOURCE_DESC plain_texture_desc(DXGI_FORMAT format) {
    D3D12_RESOURCE_DESC d = texture_desc(format, 4, 4);
    d.Flags = D3D12_RESOURCE_FLAG_NONE;
    return d;
}

}  // namespace

int main() {
    vktest::Device d;
    const auto status = d.initialize();
    if (status == vktest::DeviceStatus::unavailable) {
        std::printf("no Vulkan device: skipping the sRGB sibling view checks\n");
        return 77;
    }
    if (status != vktest::DeviceStatus::ready) return 1;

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

    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};

    // A UNORM texture viewed through an sRGB RTV: the 0.5 clear lands sRGB-encoded (0.5 -> ~0.735 -> ~188).
    std::uint8_t texel[4] = {};
    EXPECT(clear_one(device.p, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, true, texel) == 0);
    EXPECT(texel[0] >= 185 && texel[0] <= 190);
    EXPECT(texel[1] >= 133 && texel[1] <= 139);
    EXPECT(texel[2] >= 222 && texel[2] <= 228);
    EXPECT(texel[3] == 255);

    // An sRGB texture viewed through a UNORM RTV: the clear is stored as the linear value (0.5 -> ~128).
    EXPECT(clear_one(device.p, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM, true, texel) == 0);
    EXPECT(texel[0] >= 126 && texel[0] <= 129);
    EXPECT(texel[1] >= 62 && texel[1] <= 66);
    EXPECT(texel[2] >= 189 && texel[2] <= 193);
    EXPECT(texel[3] == 255);

    // The sibling pair on a typed BGRA8 texture (B, G, R, A bytes): accepted and encoded like the RGBA8 pair.
    EXPECT(clear_one(device.p, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, true, texel) == 0);
    EXPECT(texel[0] >= 222 && texel[0] <= 228);  // blue, 0.75 linear
    EXPECT(texel[1] >= 133 && texel[1] <= 139);  // green, 0.25 linear
    EXPECT(texel[2] >= 185 && texel[2] <= 190);  // red, 0.5 linear
    EXPECT(texel[3] == 255);
    EXPECT(clear_one(device.p, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM, true, texel) == 0);
    EXPECT(texel[0] >= 189 && texel[0] <= 193);
    EXPECT(texel[1] >= 62 && texel[1] <= 66);
    EXPECT(texel[2] >= 126 && texel[2] <= 129);
    EXPECT(texel[3] == 255);

    // The resource's own format through a null view description still clears (the pair logic leaves it alone).
    EXPECT(clear_one(device.p, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, false, texel) == 0);
    EXPECT(texel[0] >= 126 && texel[0] <= 129);

    // The other sibling formats (BGRA8 in both orders, RGBA8 SRGB) create and keep their format.
    for (const DXGI_FORMAT format : {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,
                                    DXGI_FORMAT_R8G8B8A8_UNORM_SRGB}) {
        const auto text = texture_desc(format, 4, 4);
        Ref<ID3D12Resource> tex;
        EXPECT(SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &text,
                                                         D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                         IID_PPV_ARGS(&tex.p))));
        EXPECT(tex->GetDesc().Format == format);
    }

    // A format that is not a UNORM/SRGB pair (default switch case) creates with no view-format list.
    {
        const auto text = plain_texture_desc(DXGI_FORMAT_R16G16B16A16_FLOAT);
        Ref<ID3D12Resource> tex;
        EXPECT(SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &text,
                                                         D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                         IID_PPV_ARGS(&tex.p))));
        EXPECT(tex->GetDesc().Format == DXGI_FORMAT_R16G16B16A16_FLOAT);
    }

    // A typeless texture (typeless_color path) reaches the sibling-pair test with a non-UNORM/SRGB resource format,
    // walks to the last alternative and keeps the typeless view's own resolution.
    {
        const auto text = texture_desc(DXGI_FORMAT_R8G8B8A8_TYPELESS, 4, 4);
        Ref<ID3D12Resource> tex;
        EXPECT(SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &text,
                                                         D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                                         IID_PPV_ARGS(&tex.p))));
        Ref<ID3D12DescriptorHeap> heap;
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
        EXPECT(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap.p))));
        D3D12_RENDER_TARGET_VIEW_DESC view{};
        view.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(tex.p, &view, heap->GetCPUDescriptorHandleForHeapStart());
    }

    device.p->Release();
    device.p = nullptr;
    if (d.validation_errors()) {
        std::fprintf(stderr, "%u Vulkan validation errors\n", d.validation_errors());
        return 1;
    }
    std::printf("d3d12_srgb_sibling_view_test: OK (UNORM<->SRGB RTV views clear in the view's encoding)\n");
    return 0;
}
