// Resource::GetGPUVirtualAddress on textures: a console title takes a texture's GPU virtual address as a
// CPU-writable pointer (Xbox's unified address space) and zeroes it through memset. PC D3D12 answers 0 for a
// texture; the layer hands out a zeroed host range of the texture's size instead (texture_gpu_va_scratch_bytes:
// every mip level at up to 16 bytes a texel, 0 when the description is too large to stand in for) and frees it with
// the resource.
//
// Synthetic data only; no shaders or game files.
#include "vk_test_device.h"
#include "../shims/d3d12_com.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <windows.h>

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

D3D12_RESOURCE_DESC texture_desc(UINT64 width, UINT height, UINT16 depth, UINT16 mips, DXGI_FORMAT format) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = depth > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = width;
    d.Height = height;
    d.DepthOrArraySize = depth;
    d.MipLevels = mips;
    d.Format = format;
    d.SampleDesc = {1, 0};
    return d;
}

int check_bytes() {
    // 16x8, one mip: 16 * 8 * 16 bytes a texel.
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(16, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM)) == 2048);
    // Two mips: the second is 8x4.
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(16, 8, 1, 2, DXGI_FORMAT_R8G8B8A8_UNORM)) == 2048 + 512);
    // A one-row texture walks the height to 1 and keeps counting the widths: 8 + 4 + 2 + 1 rows of 16 bytes.
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(8, 1, 1, 4, DXGI_FORMAT_R8G8B8A8_UNORM)) ==
           (8 + 4 + 2 + 1) * 16);
    // A 3D texture counts the depth slice and halves it with the width and height: 4x4x2 then 2x2x1.
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(4, 4, 2, 2, DXGI_FORMAT_R8G8B8A8_UNORM)) ==
           4 * 4 * 2 * 16 + 2 * 2 * 1 * 16);
    // A zero height, depth or mip count means one (implicit mips and a 1D texture).
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(4, 0, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM)) == 4 * 16);
    // Exactly the 256 MiB cap is accepted; one texel row more (or a second mip after reaching it) is refused.
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(16384, 1024, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM)) ==
           (std::uint64_t(1) << 28));
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(16384, 1025, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM)) == 0);
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(16384, 1024, 1, 2, DXGI_FORMAT_R8G8B8A8_UNORM)) == 0);
    // A dimension over 1 Mi is refused before any multiply.
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc((UINT64(1) << 20) + 1, 1, 1, 1,
                                                                DXGI_FORMAT_R8G8B8A8_UNORM)) == 0);
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(1, (1u << 20) + 1, 1, 1,
                                                                DXGI_FORMAT_R8G8B8A8_UNORM)) == 0);
    EXPECT(rt::d3d12::texture_gpu_va_scratch_bytes(texture_desc(1, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM)) == 16);
    return 0;
}

}  // namespace

int main() {
    if (check_bytes()) return 1;

    vktest::Device d;
    d.request_buffer_device_address = true;  // the GPU address arena needs it (buffer VAs)
    const auto status = d.initialize();
    if (status == vktest::DeviceStatus::unavailable) {
        std::printf("no Vulkan device: skipping the GetGPUVirtualAddress texture checks\n");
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
    info.buffer_device_address = d.buffer_device_address;
    Ref<ID3D12Device> device;
    EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&device.p))));

    const D3D12_HEAP_PROPERTIES def{D3D12_HEAP_TYPE_DEFAULT};

    // A committed texture hands out a non-null, zeroed, writable host range; the same call returns the same range.
    const auto desc = texture_desc(16, 8, 1, 2, DXGI_FORMAT_R8G8B8A8_UNORM);
    Ref<ID3D12Resource> texture;
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                     nullptr, IID_PPV_ARGS(&texture.p))));
    const D3D12_GPU_VIRTUAL_ADDRESS va = texture->GetGPUVirtualAddress();
    EXPECT(va != 0);
    EXPECT(texture->GetGPUVirtualAddress() == va);
    auto* const bytes = reinterpret_cast<unsigned char*>(static_cast<std::uintptr_t>(va));
    for (std::size_t i = 0; i < 2560; ++i) EXPECT(bytes[i] == 0);
    std::memset(bytes, 0x5a, 2560);  // the whole computed range is mapped
    EXPECT(bytes[0] == 0x5a && bytes[2559] == 0x5a);
    MEMORY_BASIC_INFORMATION region{};
    EXPECT(VirtualQuery(bytes, &region, sizeof(region)) != 0);
    EXPECT(region.State == MEM_COMMIT && region.RegionSize >= 2560);

    // A 3D texture with implicit mips takes the same path.
    const auto volume_desc = texture_desc(4, 4, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
    Ref<ID3D12Resource> volume;
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &volume_desc,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&volume.p))));
    const D3D12_GPU_VIRTUAL_ADDRESS volume_va = volume->GetGPUVirtualAddress();
    EXPECT(volume_va != 0 && volume_va != va);

    // A buffer still reports its own GPU virtual address, not a scratch range.
    D3D12_RESOURCE_DESC buffer_desc{};
    buffer_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer_desc.Width = 256;
    buffer_desc.Height = 1;
    buffer_desc.DepthOrArraySize = 1;
    buffer_desc.MipLevels = 1;
    buffer_desc.SampleDesc.Count = 1;
    buffer_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Ref<ID3D12Resource> buffer;
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&def, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer.p))));
    EXPECT(buffer->GetGPUVirtualAddress() != 0);

    // Releasing the resource frees the host range: the range is no longer committed to this process.
    const auto probe = bytes;
    texture.p->Release();
    texture.p = nullptr;
    std::memset(&region, 0, sizeof(region));
    EXPECT(!VirtualQuery(probe, &region, sizeof(region)) || region.State != MEM_COMMIT);

    volume.p->Release();
    volume.p = nullptr;
    buffer.p->Release();
    buffer.p = nullptr;
    device.p->Release();
    device.p = nullptr;
    if (d.validation_errors()) {
        std::fprintf(stderr, "%u Vulkan validation errors\n", d.validation_errors());
        return 1;
    }
    std::printf("d3d12_texture_gpu_va_test: OK (scratch sizes checked, texture VA %llx zeroed and writable)\n",
                static_cast<unsigned long long>(va));
    return 0;
}
