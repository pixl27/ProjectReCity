// Console Xbox CreateDescriptorHeap (issue #313 comment 7107265058) passes a 16-byte PC
// D3D12_DESCRIPTOR_HEAP_DESC followed by address at +0x10 and size at +0x18. The title asserts
// GetCPUDescriptorHandleForHeapStart() == address. This tests the explicit ReCity console-heap
// creation path used by the Xbox device proxy slot 14 and the arena shadow that backs the heap
// (descriptor-table VAs inside the console range map into it; titles do not own that range).
#include "vk_test_device.h"
#include "d3d12_test_shaders.h"
#include "../shims/d3d12_com.h"
#include "../shims/d3d12_xs_device.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

struct VirtualBuffer {
    std::uint8_t* p = nullptr;
    ~VirtualBuffer() { if (p) VirtualFree(p, 0, MEM_RELEASE); }
};

template <class T>
struct Ref {
    T* p = nullptr;
    ~Ref() { if (p) p->Release(); }
    T** put() {
        if (p) {
            p->Release();
            p = nullptr;
        }
        return &p;
    }
    T* get() const { return p; }
    T* operator->() const { return p; }
};

bool check_console_addressed_heap(ID3D12Device* device) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = 8;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    desc.NodeMask = 0;
    const D3D12_GPU_VIRTUAL_ADDRESS address = 0x112233440000ull;
    const std::uint64_t size = 8ull * 32ull;

    Ref<ID3D12DescriptorHeap> heap;
    const HRESULT hr = rt::d3d12::create_console_descriptor_heap(
        device, &desc, address, size, IID_PPV_ARGS(heap.put()));
    if (FAILED(hr) || !heap.get()) {
        std::fprintf(stderr, "create_console_descriptor_heap failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    const auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    if (cpu.ptr != static_cast<SIZE_T>(address)) {
        std::fprintf(stderr, "CPU heap start mismatch: got 0x%llx want 0x%llx\n",
                     static_cast<unsigned long long>(cpu.ptr), static_cast<unsigned long long>(address));
        return false;
    }
    const auto gpu = heap->GetGPUDescriptorHandleForHeapStart();
    if (gpu.ptr != address) {
        std::fprintf(stderr, "GPU heap start mismatch: got 0x%llx want 0x%llx\n",
                     static_cast<unsigned long long>(gpu.ptr), static_cast<unsigned long long>(address));
        return false;
    }
    const D3D12_DESCRIPTOR_HEAP_DESC got = heap->GetDesc();
    if (got.Type != desc.Type || got.NumDescriptors != desc.NumDescriptors || got.Flags != desc.Flags ||
        got.NodeMask != 1) {
        std::fprintf(stderr, "GetDesc mismatch\n");
        return false;
    }
    // The heap has an arena shadow: a descriptor table inside it maps to another address (the shadow range), while a
    // VA outside every console heap is returned unchanged. The title address here is unmapped, so this also covers
    // the zero-fill path for uncommitted title pages.
    const std::uint64_t table = address + 2ull * 32ull;
    const std::uint64_t mapped = rt::d3d12::console_descriptor_table_va(table, 2);
    if (!mapped || mapped == table) {
        std::fprintf(stderr, "console descriptor table was not translated: got 0x%llx title 0x%llx\n",
                     static_cast<unsigned long long>(mapped), static_cast<unsigned long long>(table));
        return false;
    }
    const std::uint64_t outside = address + 0x100000ull;
    if (rt::d3d12::console_descriptor_table_va(outside, 2) != outside) {
        std::fprintf(stderr, "a VA outside the console heap was translated\n");
        return false;
    }
    return true;
}

bool check_xs_proxy_slot14(ID3D12Device* real_device) {
    void* proxy_raw = nullptr;
    real_device->AddRef();  // the proxy takes ownership of one reference; main's Ref keeps its own
    if (FAILED(rt::d3d12_xs::create_device_proxy(real_device, __uuidof(ID3D12Device), &proxy_raw)) || !proxy_raw) {
        real_device->Release();
        std::fprintf(stderr, "create_device_proxy failed\n");
        return false;
    }
    Ref<ID3D12Device> proxy;
    proxy.p = static_cast<ID3D12Device*>(proxy_raw);

    struct ConsoleDescriptorHeapDesc {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        std::uint64_t address = 0;
        std::uint64_t size = 0;
    } console{};
    console.desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    console.desc.NumDescriptors = 4;
    console.desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    console.address = 0x556677880000ull;
    console.size = 4ull * 32ull;

    Ref<ID3D12DescriptorHeap> heap;
    const HRESULT hr = proxy->CreateDescriptorHeap(&console.desc, IID_PPV_ARGS(heap.put()));
    if (FAILED(hr) || !heap.get()) {
        std::fprintf(stderr, "proxy CreateDescriptorHeap(console) failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return false;
    }
    // The heap proxy's slot 9 has the Xbox shape (`this` only, the handle in RAX), as device_proxy_test calls it; a
    // PC C++ call through the proxy would read the hidden-pointer convention instead and get garbage.
    using XboxGetCpuHandle = SIZE_T(WINAPI*)(ID3D12DescriptorHeap*);
    void** heap_vtbl = *reinterpret_cast<void***>(heap.get());
    const D3D12_CPU_DESCRIPTOR_HANDLE cpu{reinterpret_cast<XboxGetCpuHandle>(heap_vtbl[9])(heap.get())};
    if (cpu.ptr != static_cast<SIZE_T>(console.address)) {
        std::fprintf(stderr, "proxy CPU heap start mismatch: got 0x%llx want 0x%llx\n",
                     static_cast<unsigned long long>(cpu.ptr),
                     static_cast<unsigned long long>(console.address));
        return false;
    }
    return true;
}

bool check_console_shadow_translation(ID3D12Device* device) {
    // Mapped title pages used as a console heap: descriptor-table bytes are copied into the arena shadow, buffer
    // V# descriptors whose base lies inside the heap are rewritten to the shadow, and patches are kept or dropped
    // as tables are re-bound over one another. Constants stored inside the heap range are copied with them.
    constexpr std::uint32_t kDescriptors = 64;
    constexpr std::size_t kDescriptorSize = 32;
    constexpr std::size_t kHeapBytes = std::size_t(kDescriptors) * kDescriptorSize;
    constexpr std::size_t kTitleBytes = kHeapBytes + 8192;
    VirtualBuffer title_buffer{static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, kTitleBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))};
    std::uint8_t* const title = title_buffer.p;
    if (!title) return false;
    const std::uint64_t address = reinterpret_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(title));
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = kDescriptors;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Ref<ID3D12DescriptorHeap> heap;
    const HRESULT hr = rt::d3d12::create_console_descriptor_heap(device, &desc, address, kHeapBytes,
                                                                 IID_PPV_ARGS(heap.put()));
    if (FAILED(hr) || !heap.get()) {
        std::fprintf(stderr, "console shadow heap creation failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    auto put_v = [](std::uint8_t* dst, std::uint64_t base, std::uint32_t stride, std::uint32_t records) {
        const std::uint32_t w[4] = {std::uint32_t(base),
                                    std::uint32_t((stride << 16) | ((base >> 32) & 0xffff)), records, 0};
        std::memcpy(dst, w, sizeof(w));
    };
    std::memset(title, 0, kTitleBytes);
    const std::uint32_t type_words[4] = {1, 2, 3, 0x80000000u};  // a T#, left alone by the V# rewrite
    std::memcpy(title + kDescriptorSize, type_words, sizeof(type_words));
    const std::uint64_t base_inside = address + 1024;        // constant data inside the title heap range
    put_v(title + 2 * kDescriptorSize, base_inside, 0, 4);    // V# with a base inside the heap
    put_v(title + 3 * kDescriptorSize, base_inside, 0, 0);    // zero records: not patched
    put_v(title + 4 * kDescriptorSize, 0x100000000ull, 16, 4);  // base outside the heap: left alone
    put_v(title + 5 * kDescriptorSize, base_inside + 64, 16, 4);  // rewritten, stride * records copied
    std::memset(title + 1024, 0x5a, 512);

    // The table starts at slot 2 and spans slots 2..5; the default span (0) maps eight descriptors from slot 0.
    const std::uint64_t table = address + 2 * kDescriptorSize;
    const std::uint64_t mapped = rt::d3d12::console_descriptor_table_va(table, 4);
    if (!mapped || mapped == table) {
        std::fprintf(stderr, "mapped console table was not translated\n");
        return false;
    }
    if (rt::d3d12::console_descriptor_table_va(address, 0) == address) {
        std::fprintf(stderr, "default-span table was not translated\n");
        return false;
    }
    // An overlapping table keeps the other table's V# patch and re-applies it over the fresh copy.
    const std::uint64_t overlap = address + 3 * kDescriptorSize;
    if (rt::d3d12::console_descriptor_table_va(overlap, 8) == overlap) {
        std::fprintf(stderr, "overlapping table was not translated\n");
        return false;
    }
    // Re-binding the first table drops its own patch and re-applies the one that crossed it; same shadow VA.
    if (rt::d3d12::console_descriptor_table_va(table, 4) != mapped) {
        std::fprintf(stderr, "re-bound table moved\n");
        return false;
    }
    // A span beyond 4096 descriptors is clamped and logged once; the heap size also clamps the copy, and the V#
    // rewrite walks only the slots inside that copy (nothing past the heap's shadow).
    if (rt::d3d12::console_descriptor_table_va(table, 5000) != mapped) {
        std::fprintf(stderr, "large-span table moved\n");
        return false;
    }
    // A table at the very end of the heap clamps its copy to the heap size.
    if (rt::d3d12::console_descriptor_table_va(address + kHeapBytes - kDescriptorSize, 8) == address + kHeapBytes - kDescriptorSize) {
        std::fprintf(stderr, "tail table was not clamped and translated\n");
        return false;
    }
    heap.p->Release();
    heap.p = nullptr;
    if (rt::d3d12::console_descriptor_table_va(table, 4) != table) {
        std::fprintf(stderr, "a released heap's table was still translated\n");
        return false;
    }
    return true;
}

bool check_console_shadow_arena_full(vktest::Device& vk, rt::d3d12::VulkanDeviceInfo info) {
    // A device with a tiny arena cannot back a console heap's shadow: the heap still answers with its console
    // handles, but no shadow is registered (the table VA is returned unchanged) and the failure is logged.
    _putenv_s("RECITY_ARENA_MB", "1");
    Ref<ID3D12Device> device;
    const HRESULT created = rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(device.put()));
    _putenv_s("RECITY_ARENA_MB", "");
    if (FAILED(created) || !device.get()) {
        std::fprintf(stderr, "tiny-arena device creation failed: 0x%08lx\n", static_cast<unsigned long>(created));
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = 700000;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    const std::uint64_t address = 0x445566770000ull;
    Ref<ID3D12DescriptorHeap> heap;
    const HRESULT hr = rt::d3d12::create_console_descriptor_heap(device.get(), &desc, address, 700000ull * 32ull,
                                                                 IID_PPV_ARGS(heap.put()));
    if (FAILED(hr) || !heap.get()) {
        std::fprintf(stderr, "tiny-arena console heap creation failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    if (rt::d3d12::console_descriptor_table_va(address, 4) != address) {
        std::fprintf(stderr, "a console table translated without an arena shadow\n");
        return false;
    }
    return true;
}

bool check_console_table_binding(ID3D12Device* device) {
    // A root signature with a descriptor table spanning two ranges (an explicit offset and offset append) records
    // the table's descriptor span; binding a console heap VA into it translates through console_descriptor_table_va.
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 2;
    ranges[0].BaseShaderRegister = 0;
    ranges[0].OffsetInDescriptorsFromTableStart = 0;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
    ranges[1].NumDescriptors = 3;
    ranges[1].BaseShaderRegister = 0;
    ranges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    D3D12_ROOT_PARAMETER param{};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    param.DescriptorTable = {2, ranges};
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
    rs_desc.Desc_1_0 = {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    const auto blob = d3d12test::serialize_root_signature(rs_desc);
    if (blob.empty()) {
        std::fprintf(stderr, "root signature serialization failed\n");
        return false;
    }
    Ref<ID3D12RootSignature> signature;
    if (FAILED(device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(signature.put())))) {
        std::fprintf(stderr, "CreateRootSignature(table) failed\n");
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = 16;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    const std::uint64_t heap_address = 0x334455660000ull;
    Ref<ID3D12DescriptorHeap> heap;
    if (FAILED(rt::d3d12::create_console_descriptor_heap(device, &desc, heap_address, 16ull * 32ull,
                                                         IID_PPV_ARGS(heap.put())))) {
        std::fprintf(stderr, "console heap for table binding failed\n");
        return false;
    }
    Ref<ID3D12CommandAllocator> allocator;
    Ref<ID3D12GraphicsCommandList> list;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put()))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr,
                                         IID_PPV_ARGS(list.put())))) {
        std::fprintf(stderr, "command list creation failed\n");
        return false;
    }
    const D3D12_GPU_DESCRIPTOR_HANDLE table{heap_address + 3ull * 32ull};
    list->SetGraphicsRootSignature(signature.get());
    list->SetGraphicsRootDescriptorTable(0, table);
    list->SetComputeRootSignature(signature.get());
    list->SetComputeRootDescriptorTable(0, table);
    if (FAILED(list->Close())) {
        std::fprintf(stderr, "command list close failed\n");
        return false;
    }
    return true;
}

bool check_normal_heap_unchanged(ID3D12Device* device) {
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    desc.NumDescriptors = 4;
    desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    Ref<ID3D12DescriptorHeap> heap;
    const HRESULT hr = device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(heap.put()));
    if (FAILED(hr) || !heap.get()) {
        std::fprintf(stderr, "CreateDescriptorHeap(normal) failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return false;
    }
    const auto cpu = heap->GetCPUDescriptorHandleForHeapStart();
    if (cpu.ptr == 0) {
        std::fprintf(stderr, "normal heap CPU start is null\n");
        return false;
    }
    return true;
}

}  // namespace

int main() {
    vktest::Device vk;
    vk.request_buffer_device_address = true;  // the descriptor heap shadow lives in the GPU address arena
    const auto status = vk.initialize();
    if (status == vktest::DeviceStatus::unavailable) return 77;
    if (status != vktest::DeviceStatus::ready) return 1;
    if (!vk.buffer_device_address) {
        std::fprintf(stderr, "bufferDeviceAddress is required for the console heap shadow\n");
        return 77;
    }

    Ref<ID3D12Device> device;
    rt::d3d12::VulkanDeviceInfo info{};
    info.get_instance_proc = vk.instance_proc;
    info.instance = vk.instance;
    info.physical = vk.physical;
    info.device = vk.device;
    info.queue = vk.queue;
    info.queue_family = vk.family;
    info.buffer_device_address = vk.buffer_device_address;
    if (FAILED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(device.put()))) || !device.get()) {
        std::fprintf(stderr, "create_vulkan_device failed\n");
        return 1;
    }

    if (!check_normal_heap_unchanged(device.get())) return 1;
    if (!check_console_addressed_heap(device.get())) return 1;
    if (!check_xs_proxy_slot14(device.get())) return 1;
    if (!check_console_shadow_translation(device.get())) return 1;
    if (!check_console_table_binding(device.get())) return 1;
    if (!check_console_shadow_arena_full(vk, info)) return 1;
    std::fprintf(stderr, "ok\n");
    return 0;
}
