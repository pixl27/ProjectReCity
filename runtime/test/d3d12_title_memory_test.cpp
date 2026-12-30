// Title memory the game allocated outside D3D12: on the console a title's CPU pointer is also the GPU address. A
// VA no resource holds is imported from the host pages on first use with VK_EXT_external_memory_host and kept in a
// VkBuffer under that address: VA-based commands (WriteBufferImmediate) bind it through VulkanContext::buffer_at,
// and a buffer V# (CBV/SRV/UAV descriptors, root descriptors) is rewritten to the buffer's device address minus
// heap_base (shader_buffer_base). A reserved page is not importable and the VA stays as given.
//
// Synthetic data only; no shaders or game files. Needs VK_EXT_external_memory_host (skips 77 without it).
#include "vk_test_device.h"
#include "d3d12_test_shaders.h"
#include "../shims/d3d12_com.h"
#include "../src/gfx10_descriptors.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

}  // namespace

int main() {
    vktest::Device d;
    d.request_buffer_device_address = true;
    const auto status = d.initialize();
    if (status == vktest::DeviceStatus::unavailable) return 77;
    if (status != vktest::DeviceStatus::ready) return 1;
    if (!d.host_pointer_alignment) {
        std::printf("no VK_EXT_external_memory_host: skipping the title-memory checks\n");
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
    info.buffer_device_address = d.buffer_device_address;
    info.host_pointer_alignment = d.host_pointer_alignment;
    Ref<ID3D12Device> device;
    EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&device.p))));

    // Host pages the game would own outside D3D12 (page-aligned, committed, writable).
    constexpr std::size_t kPage = 4096;
    void* pages = VirtualAlloc(nullptr, kPage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    EXPECT(pages != nullptr);
    std::memset(pages, 0x11, kPage);
    const auto va = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pages));

    // The helper passes null through, and imports the host pages for a VA no resource holds: the shader base is
    // the imported buffer's device address minus heap_base (never the raw CPU pointer), and a second call hits
    // the cached range.
    EXPECT(rt::d3d12::root_descriptor_shader_va(nullptr, va) == va);
    EXPECT(rt::d3d12::root_descriptor_shader_va(device.p, 0) == 0);
    const std::uint64_t shader_base = rt::d3d12::root_descriptor_shader_va(device.p, va);
    EXPECT(shader_base != 0 && shader_base != va);
    EXPECT(rt::d3d12::root_descriptor_shader_va(device.p, va) == shader_base);

    // A second allocation imports its own range (the cached one does not hold it).
    void* other = VirtualAlloc(nullptr, kPage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    EXPECT(other != nullptr);
    std::memset(other, 0x22, kPage);
    const auto va2 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(other));
    const std::uint64_t shader_base2 = rt::d3d12::root_descriptor_shader_va(device.p, va2);
    EXPECT(shader_base2 != 0 && shader_base2 != va2 && shader_base2 != shader_base);

    // A VA in the arena range is not title memory; an unbacked one comes back unchanged.
    EXPECT(rt::d3d12::root_descriptor_shader_va(device.p, 0x1000) == 0x1000);

    // A reserved page is not importable: the VA comes back unchanged, and the refused range is cached (a second
    // call gives the same answer without walking the pages again).
    void* reserved = VirtualAlloc(nullptr, kPage, MEM_RESERVE, PAGE_READWRITE);
    EXPECT(reserved != nullptr);
    const auto reserved_va = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(reserved));
    EXPECT(rt::d3d12::root_descriptor_shader_va(device.p, reserved_va) == reserved_va);
    EXPECT(rt::d3d12::root_descriptor_shader_va(device.p, reserved_va) == reserved_va);
    VirtualFree(reserved, 0, MEM_RELEASE);

    // A device without VK_EXT_external_memory_host (host_pointer_alignment 0) refuses title memory once and
    // leaves the VA alone.
    {
        rt::d3d12::VulkanDeviceInfo no_host = info;
        no_host.host_pointer_alignment = 0;
        Ref<ID3D12Device> plain;
        EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(no_host, IID_PPV_ARGS(&plain.p))));
        EXPECT(rt::d3d12::root_descriptor_shader_va(plain.p, va) == va);
        EXPECT(rt::d3d12::root_descriptor_shader_va(plain.p, va2) == va2);
    }

    // Refused host-page imports are cached negatively. A committed page beyond the device's range cap is refused
    // without importing, and a cap value that is not a positive number falls back to the default.
    {
        void* third = VirtualAlloc(nullptr, kPage, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        EXPECT(third != nullptr);
        std::memset(third, 0x33, kPage);
        const auto va3 = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(third));
        _putenv_s("RECITY_TITLE_MEMORY_MAX_RANGES", "2");
        Ref<ID3D12Device> capped;
        EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&capped.p))));
        const std::uint64_t capped_base = rt::d3d12::root_descriptor_shader_va(capped.p, va);
        EXPECT(capped_base != 0 && capped_base != va);
        EXPECT(rt::d3d12::root_descriptor_shader_va(capped.p, va2) != va2);  // second import fills the cap
        EXPECT(rt::d3d12::root_descriptor_shader_va(capped.p, va3) == va3);  // third is refused by the cap
        EXPECT(rt::d3d12::root_descriptor_shader_va(capped.p, va3) == va3);  // and the refusal is cached
        EXPECT(rt::d3d12::root_descriptor_shader_va(capped.p, va) == capped_base);
        _putenv_s("RECITY_TITLE_MEMORY_MAX_RANGES", "bogus");
        Ref<ID3D12Device> defaulted;
        EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&defaulted.p))));
        EXPECT(rt::d3d12::root_descriptor_shader_va(defaulted.p, va3) != va3);  // default cap imports it
        _putenv_s("RECITY_TITLE_MEMORY_MAX_RANGES", "");
        VirtualFree(third, 0, MEM_RELEASE);
    }

    // Buffers created by the device report their own arena VA (the registered-buffer path of the helper).
    const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
    const D3D12_RESOURCE_FLAGS uav_flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto buffer_desc = d3d12test::buffer_desc(4096, uav_flags);
    Ref<ID3D12Resource> buffer, counter;
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&buffer.p))));
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &buffer_desc,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&counter.p))));
    const std::uint64_t buffer_va = buffer->GetGPUVirtualAddress();
    EXPECT(buffer_va != 0);
    EXPECT(rt::d3d12::root_descriptor_shader_va(device.p, buffer_va) == buffer_va);

    // WriteBufferImmediate to the host VA: the VA-based command finds the imported pages through buffer_at and
    // the value lands in the host memory.
    {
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
        D3D12_WRITEBUFFERIMMEDIATE_PARAMETER write{};
        write.Dest = va + 8;
        write.Value = 0x12345678u;
        Ref<ID3D12GraphicsCommandList2> list2;
        EXPECT(SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list2.p))));
        list2->WriteBufferImmediate(1, &write, nullptr);
        EXPECT(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {list.p};
        queue->ExecuteCommandLists(1, lists);
        EXPECT(rt::d3d12::last_execute_result(queue.p) == recity::ReplayResult::success);
        EXPECT(SUCCEEDED(queue->Signal(fence.p, 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, nullptr)));
        std::uint32_t landed = 0;
        std::memcpy(&landed, static_cast<const std::uint8_t*>(pages) + 8, sizeof(landed));
        EXPECT(landed == 0x12345678u);

        // A VA-based command to a page that cannot be imported fails the list as unresolved.
        void* dead = VirtualAlloc(nullptr, kPage, MEM_RESERVE, PAGE_READWRITE);
        EXPECT(dead != nullptr);
        const auto dead_va = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(dead));
        EXPECT(SUCCEEDED(list->Reset(alloc.p, nullptr)));
        D3D12_WRITEBUFFERIMMEDIATE_PARAMETER miss{};
        miss.Dest = dead_va;
        miss.Value = 0xdeadbeefu;
        list2->WriteBufferImmediate(1, &miss, nullptr);
        EXPECT(SUCCEEDED(list->Close()));
        ID3D12CommandList* misses[] = {list.p};
        queue->ExecuteCommandLists(1, misses);
        EXPECT(rt::d3d12::last_execute_result(queue.p) == recity::ReplayResult::unresolved_resource);
        VirtualFree(dead, 0, MEM_RELEASE);
    }

    // Buffer V#s: a CBV over the host VA encodes the translated base (the helper's answer), not the raw pointer.
    Ref<ID3D12DescriptorHeap> heap;
    const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    EXPECT(SUCCEEDED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap.p))));
    const D3D12_CPU_DESCRIPTOR_HANDLE first = heap->GetCPUDescriptorHandleForHeapStart();
    const UINT stride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE handle = first;
    {
        D3D12_CONSTANT_BUFFER_VIEW_DESC cbv{};
        cbv.BufferLocation = va;
        cbv.SizeInBytes = 256;
        device->CreateConstantBufferView(&cbv, handle);
        recity::gfx10::Buffer expected_buffer{};
        expected_buffer.address = shader_base;
        expected_buffer.stride = 0;
        expected_buffer.num_records = 256;
        expected_buffer.format = recity::gfx10::format_from_vulkan(VK_FORMAT_R32_UINT);
        expected_buffer.oob_select = recity::gfx10::OobSelect::raw;
        const recity::gfx10::BufferWords expected = recity::gfx10::encode(expected_buffer);
        EXPECT(std::memcmp(reinterpret_cast<const void*>(handle.ptr), expected.data(), sizeof(expected)) == 0);

        // The converted raw-pointer V# differs from the translated one.
        recity::gfx10::Buffer raw_buffer = expected_buffer;
        raw_buffer.address = va;
        const recity::gfx10::BufferWords raw = recity::gfx10::encode(raw_buffer);
        EXPECT(std::memcmp(reinterpret_cast<const void*>(handle.ptr), raw.data(), sizeof(raw)) != 0);
    }
    handle.ptr += stride;

    // A buffer SRV and a structured UAV with a counter take the registered-buffer path without changing the V#.
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_UNKNOWN;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer = D3D12_BUFFER_SRV{0, 16, 4, D3D12_BUFFER_SRV_FLAG_NONE};
        device->CreateShaderResourceView(buffer.p, &srv, handle);
        std::uint32_t words[8] = {};
        std::memcpy(words, reinterpret_cast<const void*>(handle.ptr), sizeof(words));
        EXPECT(words[0] | words[1] | words[2] | words[3]);
        handle.ptr += stride;

        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_UNKNOWN;
        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        uav.Buffer = D3D12_BUFFER_UAV{0, 16, 4, 0, D3D12_BUFFER_UAV_FLAG_NONE};
        device->CreateUnorderedAccessView(buffer.p, counter.p, &uav, handle);
        std::memcpy(words, reinterpret_cast<const void*>(handle.ptr), sizeof(words));
        EXPECT(words[0] | words[1] | words[2] | words[3]);
        handle.ptr += stride;
    }

    // A root descriptor VA goes through the same translation (the host VA still records cleanly into the list).
    {
        const std::vector<std::uint8_t> blob = [&] {
            D3D12_ROOT_PARAMETER param{};
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            param.Descriptor = {1, 0};
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc{};
            desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
            desc.Desc_1_0 = {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
            return d3d12test::serialize_root_signature(desc);
        }();
        if (!blob.empty()) {
            Ref<ID3D12RootSignature> signature;
            EXPECT(SUCCEEDED(device->CreateRootSignature(0, blob.data(), blob.size(),
                                                         IID_PPV_ARGS(&signature.p))));
            Ref<ID3D12CommandAllocator> alloc;
            Ref<ID3D12GraphicsCommandList> list;
            EXPECT(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc.p))));
            EXPECT(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.p, nullptr,
                                                       IID_PPV_ARGS(&list.p))));
            list->SetGraphicsRootSignature(signature.p);
            list->SetGraphicsRootConstantBufferView(0, va);
            EXPECT(SUCCEEDED(list->Close()));
        } else {
            std::printf("d3d12 serialization unavailable: root-descriptor check skipped\n");
        }
    }

    buffer.p->Release();
    buffer.p = nullptr;
    counter.p->Release();
    counter.p = nullptr;
    device.p->Release();
    device.p = nullptr;
    VirtualFree(pages, 0, MEM_RELEASE);
    VirtualFree(other, 0, MEM_RELEASE);
    if (d.validation_errors()) {
        std::fprintf(stderr, "%u Vulkan validation errors\n", d.validation_errors());
        return 1;
    }
    std::printf("d3d12_title_memory_test: OK (title VA shader base 0x%llx / 0x%llx, WriteBufferImmediate landed)\n",
                static_cast<unsigned long long>(shader_base), static_cast<unsigned long long>(shader_base2));
    return 0;
}
