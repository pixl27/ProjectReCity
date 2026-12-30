// Synthetic dual-ABI test for struct-returned-by-value thunks in d3d12_xs_device.cpp.
//
// Exercises device slots 25 (GetResourceAllocationInfo), 26 (GetCustomHeapProperties),
// 56 (GetResourceAllocationInfo1), 68 (GetResourceAllocationInfo2), heap slot 8 (GetDesc),
// and queue slot 18 (GetDesc) over mock COM objects (no GPU, no D3D12 runtime) under both
// calling conventions:
//   - Standard MSVC x64 C++:  RCX = proxy (`this`), RDX = return buffer, R8.. = explicit args
//   - Xbox ABI:               RCX = return buffer,  RDX = proxy (`this`), R8.. = explicit args
#include <d3d12.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../shims/d3d12_xs_device.h"

namespace {

int g_checks = 0;
int g_failed = 0;

void check(bool ok, const char* what) {
    ++g_checks;
    std::printf("%s %s\n", ok ? "ok   " : "FAIL ", what);
    if (!ok) ++g_failed;
}

// ---- Mock ID3D12DescriptorHeap (11 slots) ----------------------------------------------------------------------

struct MockHeap {
    void** vtable;
    std::atomic<unsigned long> refs{1};
    D3D12_DESCRIPTOR_HEAP_DESC desc{};
    int get_desc_calls = 0;

    static HRESULT WINAPI qi(MockHeap* self, const IID* riid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!riid) return E_POINTER;
        if (IsEqualIID(*riid, __uuidof(IUnknown)) || IsEqualIID(*riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(*riid, __uuidof(ID3D12DeviceChild)) || IsEqualIID(*riid, __uuidof(ID3D12Pageable)) ||
            IsEqualIID(*riid, __uuidof(ID3D12DescriptorHeap))) {
            *out = self;
            add_ref(self);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    static ULONG WINAPI add_ref(MockHeap* self) { return self->refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    static ULONG WINAPI release(MockHeap* self) {
        const ULONG n = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete self;
        return n;
    }
    static D3D12_DESCRIPTOR_HEAP_DESC* WINAPI get_desc(MockHeap* self, D3D12_DESCRIPTOR_HEAP_DESC* out) {
        ++self->get_desc_calls;
        *out = self->desc;
        return out;
    }
    static std::uint64_t WINAPI unused() { return 0; }

    static void** table() {
        static void* vt[11] = {
            reinterpret_cast<void*>(&qi),       // 0 QueryInterface
            reinterpret_cast<void*>(&add_ref),  // 1 AddRef
            reinterpret_cast<void*>(&release),  // 2 Release
            reinterpret_cast<void*>(&unused),   // 3 GetPrivateData
            reinterpret_cast<void*>(&unused),   // 4 SetPrivateData
            reinterpret_cast<void*>(&unused),   // 5 SetPrivateDataInterface
            reinterpret_cast<void*>(&unused),   // 6 SetName
            reinterpret_cast<void*>(&unused),   // 7 GetDevice
            reinterpret_cast<void*>(&get_desc), // 8 GetDesc
            reinterpret_cast<void*>(&unused),   // 9 GetCPUDescriptorHandleForHeapStart
            reinterpret_cast<void*>(&unused),   // 10 GetGPUDescriptorHandleForHeapStart
        };
        return vt;
    }

    explicit MockHeap(const D3D12_DESCRIPTOR_HEAP_DESC& d) : vtable(table()), desc(d) {}
};

// ---- Mock ID3D12CommandQueue (19 slots) ------------------------------------------------------------------------

struct MockQueue {
    void** vtable;
    std::atomic<unsigned long> refs{1};
    D3D12_COMMAND_QUEUE_DESC desc{};
    int get_desc_calls = 0;
    ID3D12Resource* last_tile_res = nullptr;
    ID3D12Heap* last_tile_heap = nullptr;
    ID3D12Resource* last_copy_dst = nullptr;
    ID3D12Resource* last_copy_src = nullptr;

    static HRESULT WINAPI qi(MockQueue* self, const IID* riid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!riid) return E_POINTER;
        if (IsEqualIID(*riid, __uuidof(IUnknown)) || IsEqualIID(*riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(*riid, __uuidof(ID3D12DeviceChild)) || IsEqualIID(*riid, __uuidof(ID3D12Pageable)) ||
            IsEqualIID(*riid, __uuidof(ID3D12CommandQueue))) {
            *out = self;
            add_ref(self);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    static ULONG WINAPI add_ref(MockQueue* self) { return self->refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    static ULONG WINAPI release(MockQueue* self) {
        const ULONG n = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete self;
        return n;
    }
    static void WINAPI update_tile_mappings(MockQueue* self, ID3D12Resource* res, UINT,
                                            const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*,
                                            ID3D12Heap* heap, UINT, const D3D12_TILE_RANGE_FLAGS*, const UINT*,
                                            const UINT*, D3D12_TILE_MAPPING_FLAGS) {
        self->last_tile_res = res;
        self->last_tile_heap = heap;
    }
    static void WINAPI copy_tile_mappings(MockQueue* self, ID3D12Resource* dst,
                                          const D3D12_TILED_RESOURCE_COORDINATE*, ID3D12Resource* src,
                                          const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*,
                                          D3D12_TILE_MAPPING_FLAGS) {
        self->last_copy_dst = dst;
        self->last_copy_src = src;
    }
    static D3D12_COMMAND_QUEUE_DESC* WINAPI get_desc(MockQueue* self, D3D12_COMMAND_QUEUE_DESC* out) {
        ++self->get_desc_calls;
        *out = self->desc;
        return out;
    }
    static std::uint64_t WINAPI unused() { return 0; }

    static void** table() {
        static void* vt[19] = {};
        if (!vt[0]) {
            for (void*& slot : vt) slot = reinterpret_cast<void*>(&unused);
            vt[0] = reinterpret_cast<void*>(&qi);
            vt[1] = reinterpret_cast<void*>(&add_ref);
            vt[2] = reinterpret_cast<void*>(&release);
            vt[8] = reinterpret_cast<void*>(&update_tile_mappings);
            vt[9] = reinterpret_cast<void*>(&copy_tile_mappings);
            vt[18] = reinterpret_cast<void*>(&get_desc);
        }
        return vt;
    }

    explicit MockQueue(const D3D12_COMMAND_QUEUE_DESC& d) : vtable(table()), desc(d) {}
};

// ---- Mock ID3D12Heap (9 slots) ---------------------------------------------------------------------------------

struct MockMemoryHeap {
    void** vtable;
    std::atomic<unsigned long> refs{1};
    D3D12_HEAP_DESC desc{};
    int get_desc_calls = 0;

    static HRESULT WINAPI qi(MockMemoryHeap* self, const IID* riid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!riid) return E_POINTER;
        if (IsEqualIID(*riid, __uuidof(IUnknown)) || IsEqualIID(*riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(*riid, __uuidof(ID3D12DeviceChild)) || IsEqualIID(*riid, __uuidof(ID3D12Pageable)) ||
            IsEqualIID(*riid, __uuidof(ID3D12Heap))) {
            *out = self;
            add_ref(self);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    static ULONG WINAPI add_ref(MockMemoryHeap* self) {
        return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI release(MockMemoryHeap* self) {
        const ULONG n = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete self;
        return n;
    }
    static D3D12_HEAP_DESC* WINAPI get_desc(MockMemoryHeap* self, D3D12_HEAP_DESC* out) {
        ++self->get_desc_calls;
        *out = self->desc;
        return out;
    }
    static std::uint64_t WINAPI unused() { return 0; }

    static void** table() {
        static void* vt[9] = {};
        if (!vt[0]) {
            for (void*& slot : vt) slot = reinterpret_cast<void*>(&unused);
            vt[0] = reinterpret_cast<void*>(&qi);
            vt[1] = reinterpret_cast<void*>(&add_ref);
            vt[2] = reinterpret_cast<void*>(&release);
            vt[8] = reinterpret_cast<void*>(&get_desc);
        }
        return vt;
    }

    explicit MockMemoryHeap(const D3D12_HEAP_DESC& d) : vtable(table()), desc(d) {}
};

// ---- Mock ID3D12Resource (15 slots) / ID3D12Resource2 (17 slots) -----------------------------------------------

struct MockResource {
    void** vtable;
    std::atomic<unsigned long> refs{1};
    D3D12_RESOURCE_DESC desc{};
    D3D12_RESOURCE_DESC1 desc1{};
    bool supports_res2 = false;
    int get_desc_calls = 0;
    int get_desc1_calls = 0;

    static HRESULT WINAPI qi(MockResource* self, const IID* riid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!riid) return E_POINTER;
        const bool ok = IsEqualIID(*riid, __uuidof(IUnknown)) || IsEqualIID(*riid, __uuidof(ID3D12Object)) ||
                        IsEqualIID(*riid, __uuidof(ID3D12DeviceChild)) || IsEqualIID(*riid, __uuidof(ID3D12Pageable)) ||
                        IsEqualIID(*riid, __uuidof(ID3D12Resource)) ||
                        (self->supports_res2 && (IsEqualIID(*riid, __uuidof(ID3D12Resource1)) ||
                                                 IsEqualIID(*riid, __uuidof(ID3D12Resource2))));
        if (ok) {
            *out = self;
            add_ref(self);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    static ULONG WINAPI add_ref(MockResource* self) {
        return self->refs.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    static ULONG WINAPI release(MockResource* self) {
        const ULONG n = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete self;
        return n;
    }
    static D3D12_RESOURCE_DESC* WINAPI get_desc(MockResource* self, D3D12_RESOURCE_DESC* out) {
        ++self->get_desc_calls;
        *out = self->desc;
        return out;
    }
    static D3D12_RESOURCE_DESC1* WINAPI get_desc1(MockResource* self, D3D12_RESOURCE_DESC1* out) {
        ++self->get_desc1_calls;
        *out = self->desc1;
        return out;
    }
    static std::uint64_t WINAPI unused() { return 0; }

    static void** table() {
        static void* vt[17] = {};
        if (!vt[0]) {
            for (void*& slot : vt) slot = reinterpret_cast<void*>(&unused);
            vt[0] = reinterpret_cast<void*>(&qi);
            vt[1] = reinterpret_cast<void*>(&add_ref);
            vt[2] = reinterpret_cast<void*>(&release);
            vt[10] = reinterpret_cast<void*>(&get_desc);
            vt[16] = reinterpret_cast<void*>(&get_desc1);
        }
        return vt;
    }

    explicit MockResource(const D3D12_RESOURCE_DESC& d, bool res2 = false)
        : vtable(table()), desc(d), supports_res2(res2) {
        desc1.Dimension = d.Dimension;
        desc1.Alignment = d.Alignment;
        desc1.Width = d.Width;
        desc1.Height = d.Height;
        desc1.DepthOrArraySize = d.DepthOrArraySize;
        desc1.MipLevels = d.MipLevels;
        desc1.Format = d.Format;
        desc1.SampleDesc = d.SampleDesc;
        desc1.Layout = d.Layout;
        desc1.Flags = d.Flags;
        desc1.SamplerFeedbackMipRegion = {4, 8, 1};
    }
};

// ---- Mock ID3D12GraphicsCommandList (60 slots) -----------------------------------------------------------------

struct MockList {
    void** vtable;
    std::atomic<unsigned long> refs{1};
    ID3D12Resource* last_buf_dst = nullptr;
    ID3D12Resource* last_buf_src = nullptr;
    ID3D12Resource* last_tex_dst = nullptr;
    ID3D12Resource* last_tex_src = nullptr;
    ID3D12Resource* last_copy_dst = nullptr;
    ID3D12Resource* last_copy_src = nullptr;
    ID3D12Resource* last_resolve_dst = nullptr;
    ID3D12Resource* last_resolve_src = nullptr;
    ID3D12Resource* last_barrier_trans = nullptr;
    ID3D12Resource* last_barrier_alias_before = nullptr;
    ID3D12Resource* last_barrier_alias_after = nullptr;
    ID3D12Resource* last_barrier_uav = nullptr;

    static HRESULT WINAPI qi(MockList* self, const IID* riid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!riid) return E_POINTER;
        if (IsEqualIID(*riid, __uuidof(IUnknown)) || IsEqualIID(*riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(*riid, __uuidof(ID3D12DeviceChild)) || IsEqualIID(*riid, __uuidof(ID3D12CommandList)) ||
            IsEqualIID(*riid, __uuidof(ID3D12GraphicsCommandList))) {
            *out = self;
            add_ref(self);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    static ULONG WINAPI add_ref(MockList* self) { return self->refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    static ULONG WINAPI release(MockList* self) {
        const ULONG n = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete self;
        return n;
    }
    static void WINAPI copy_buffer_region(MockList* self, ID3D12Resource* dst, UINT64, ID3D12Resource* src, UINT64,
                                          UINT64) {
        self->last_buf_dst = dst;
        self->last_buf_src = src;
    }
    static void WINAPI copy_texture_region(MockList* self, const D3D12_TEXTURE_COPY_LOCATION* dst, UINT, UINT, UINT,
                                           const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX*) {
        self->last_tex_dst = dst ? dst->pResource : nullptr;
        self->last_tex_src = src ? src->pResource : nullptr;
    }
    static void WINAPI copy_resource(MockList* self, ID3D12Resource* dst, ID3D12Resource* src) {
        self->last_copy_dst = dst;
        self->last_copy_src = src;
    }
    static void WINAPI resolve_subresource(MockList* self, ID3D12Resource* dst, UINT, ID3D12Resource* src, UINT,
                                           DXGI_FORMAT) {
        self->last_resolve_dst = dst;
        self->last_resolve_src = src;
    }
    static void WINAPI resource_barrier(MockList* self, UINT count, const D3D12_RESOURCE_BARRIER* barriers) {
        for (UINT i = 0; i < count; ++i) {
            if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
                self->last_barrier_trans = barriers[i].Transition.pResource;
            else if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_ALIASING) {
                self->last_barrier_alias_before = barriers[i].Aliasing.pResourceBefore;
                self->last_barrier_alias_after = barriers[i].Aliasing.pResourceAfter;
            } else if (barriers[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
                self->last_barrier_uav = barriers[i].UAV.pResource;
        }
    }
    static std::uint64_t WINAPI unused() { return 0; }

    static void** table() {
        static void* vt[60] = {};
        if (!vt[0]) {
            for (void*& slot : vt) slot = reinterpret_cast<void*>(&unused);
            vt[0] = reinterpret_cast<void*>(&qi);
            vt[1] = reinterpret_cast<void*>(&add_ref);
            vt[2] = reinterpret_cast<void*>(&release);
            vt[15] = reinterpret_cast<void*>(&copy_buffer_region);
            vt[16] = reinterpret_cast<void*>(&copy_texture_region);
            vt[17] = reinterpret_cast<void*>(&copy_resource);
            vt[19] = reinterpret_cast<void*>(&resolve_subresource);
            vt[26] = reinterpret_cast<void*>(&resource_barrier);
        }
        return vt;
    }

    MockList() : vtable(table()) {}
};

// ---- Mock ID3D12Device8 (73 slots), or ID3D12Device12 (81 slots) when g_device12 is set ------------------------

bool g_device12 = false;  // set before the mock is created; only the --wait-event-moved mode sets it

struct MockDevice {
    void** vtable;
    std::atomic<unsigned long> refs{1};

    // Recorded last arguments for verification.
    UINT last_visible_mask = 0;
    UINT last_num_descs = 0;
    const void* last_descs = nullptr;
    D3D12_RESOURCE_ALLOCATION_INFO1* last_info1 = nullptr;
    UINT last_node_mask = 0;
    D3D12_HEAP_TYPE last_heap_type = D3D12_HEAP_TYPE_DEFAULT;
    ID3D12Heap* last_placed_heap = nullptr;
    ID3D12Resource* last_srv_resource = nullptr;
    int slot25_calls = 0;
    int slot26_calls = 0;
    int slot43_calls = 0;
    int slot56_calls = 0;
    int slot68_calls = 0;
    int slot80_calls = 0;
    const UINT32* last_num_castable = nullptr;
    const DXGI_FORMAT* const* last_castable = nullptr;
    LUID adapter_luid{0x12345678u, 0x00000042};

    static HRESULT WINAPI qi(MockDevice* self, const IID* riid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!riid) return E_POINTER;
        if (IsEqualIID(*riid, __uuidof(IUnknown)) || IsEqualIID(*riid, __uuidof(ID3D12Object)) ||
            IsEqualIID(*riid, __uuidof(ID3D12Device)) || IsEqualIID(*riid, __uuidof(ID3D12Device1)) ||
            IsEqualIID(*riid, __uuidof(ID3D12Device2)) || IsEqualIID(*riid, __uuidof(ID3D12Device3)) ||
            IsEqualIID(*riid, __uuidof(ID3D12Device4)) || IsEqualIID(*riid, __uuidof(ID3D12Device5)) ||
            IsEqualIID(*riid, __uuidof(ID3D12Device6)) || IsEqualIID(*riid, __uuidof(ID3D12Device7)) ||
            IsEqualIID(*riid, __uuidof(ID3D12Device8)) ||
            (g_device12 && (IsEqualIID(*riid, __uuidof(ID3D12Device9)) || IsEqualIID(*riid, __uuidof(ID3D12Device10)) ||
                            IsEqualIID(*riid, __uuidof(ID3D12Device11)) ||
                            IsEqualIID(*riid, __uuidof(ID3D12Device12))))) {
            *out = self;
            add_ref(self);
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    static ULONG WINAPI add_ref(MockDevice* self) { return self->refs.fetch_add(1, std::memory_order_relaxed) + 1; }
    static ULONG WINAPI release(MockDevice* self) {
        const ULONG n = self->refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete self;
        return n;
    }
    static HRESULT WINAPI create_command_queue(MockDevice*, const D3D12_COMMAND_QUEUE_DESC* desc, const IID* riid,
                                               void** out) {
        if (!desc || !riid || !out) return E_POINTER;
        auto* q = new MockQueue(*desc);
        const HRESULT hr = MockQueue::qi(q, riid, out);
        MockQueue::release(q);
        return hr;
    }
    static HRESULT WINAPI create_command_list(MockDevice*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*,
                                              ID3D12PipelineState*, const IID* riid, void** out) {
        if (!riid || !out) return E_POINTER;
        auto* list = new MockList();
        const HRESULT hr = MockList::qi(list, riid, out);
        MockList::release(list);
        return hr;
    }
    static HRESULT WINAPI create_committed_resource(MockDevice*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                    const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES,
                                                    const D3D12_CLEAR_VALUE*, const IID* riid, void** out) {
        if (!desc || !riid || !out) return E_POINTER;
        auto* r = new MockResource(*desc, /*res2=*/true);
        const HRESULT hr = MockResource::qi(r, riid, out);
        MockResource::release(r);
        return hr;
    }
    static HRESULT WINAPI create_descriptor_heap(MockDevice*, const D3D12_DESCRIPTOR_HEAP_DESC* desc, const IID* riid,
                                                 void** out) {
        if (!desc || !riid || !out) return E_POINTER;
        auto* h = new MockHeap(*desc);
        const HRESULT hr = MockHeap::qi(h, riid, out);
        MockHeap::release(h);
        return hr;
    }
    static void WINAPI create_srv(MockDevice* self, ID3D12Resource* resource,
                                  const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE) {
        self->last_srv_resource = resource;
    }
    static HRESULT WINAPI create_memory_heap(MockDevice*, const D3D12_HEAP_DESC* desc, const IID* riid, void** out) {
        if (!desc || !riid || !out) return E_POINTER;
        auto* h = new MockMemoryHeap(*desc);
        const HRESULT hr = MockMemoryHeap::qi(h, riid, out);
        MockMemoryHeap::release(h);
        return hr;
    }
    static HRESULT WINAPI create_placed_resource(MockDevice* self, ID3D12Heap* heap, UINT64,
                                                 const D3D12_RESOURCE_DESC* desc, D3D12_RESOURCE_STATES,
                                                 const D3D12_CLEAR_VALUE*, const IID* riid, void** out) {
        if (!desc || !riid || !out) return E_POINTER;
        self->last_placed_heap = heap;
        auto* r = new MockResource(*desc);
        const HRESULT hr = MockResource::qi(r, riid, out);
        MockResource::release(r);
        return hr;
    }
    static D3D12_RESOURCE_ALLOCATION_INFO* WINAPI get_alloc_info(MockDevice* self, D3D12_RESOURCE_ALLOCATION_INFO* out,
                                                                 UINT visible_mask, UINT num_descs,
                                                                 const D3D12_RESOURCE_DESC* descs) {
        ++self->slot25_calls;
        self->last_visible_mask = visible_mask;
        self->last_num_descs = num_descs;
        self->last_descs = descs;
        out->SizeInBytes = 0x110000ull + static_cast<UINT64>(visible_mask) * 0x100ull + num_descs;
        out->Alignment = 65536ull;
        return out;
    }
    static D3D12_HEAP_PROPERTIES* WINAPI get_custom_heap_props(MockDevice* self, D3D12_HEAP_PROPERTIES* out,
                                                               UINT node_mask, D3D12_HEAP_TYPE heap_type) {
        ++self->slot26_calls;
        self->last_node_mask = node_mask;
        self->last_heap_type = heap_type;
        out->Type = D3D12_HEAP_TYPE_CUSTOM;
        out->CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE;
        out->MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
        out->CreationNodeMask = node_mask;
        out->VisibleNodeMask = static_cast<UINT>(heap_type);
        return out;
    }
    static LUID* WINAPI get_adapter_luid(MockDevice* self, LUID* out) {
        ++self->slot43_calls;
        *out = self->adapter_luid;
        return out;
    }
    static D3D12_RESOURCE_ALLOCATION_INFO* WINAPI get_alloc_info1(MockDevice* self, D3D12_RESOURCE_ALLOCATION_INFO* out,
                                                                  UINT visible_mask, UINT num_descs,
                                                                  const D3D12_RESOURCE_DESC* descs,
                                                                  D3D12_RESOURCE_ALLOCATION_INFO1* info1) {
        ++self->slot56_calls;
        self->last_visible_mask = visible_mask;
        self->last_num_descs = num_descs;
        self->last_descs = descs;
        self->last_info1 = info1;
        if (info1) {
            info1->Offset = 0x1000ull;
            info1->Alignment = 4096ull;
            info1->SizeInBytes = 0x220000ull;
        }
        out->SizeInBytes = 0x220000ull + static_cast<UINT64>(visible_mask) * 0x100ull + num_descs;
        out->Alignment = 4096ull;
        return out;
    }
    static D3D12_RESOURCE_ALLOCATION_INFO* WINAPI get_alloc_info2(MockDevice* self, D3D12_RESOURCE_ALLOCATION_INFO* out,
                                                                  UINT visible_mask, UINT num_descs,
                                                                  const D3D12_RESOURCE_DESC1* descs,
                                                                  D3D12_RESOURCE_ALLOCATION_INFO1* info1) {
        ++self->slot68_calls;
        self->last_visible_mask = visible_mask;
        self->last_num_descs = num_descs;
        self->last_descs = descs;
        self->last_info1 = info1;
        if (info1) {
            info1->Offset = 0x2000ull;
            info1->Alignment = 131072ull;
            info1->SizeInBytes = 0x330000ull;
        }
        out->SizeInBytes = 0x330000ull + static_cast<UINT64>(visible_mask) * 0x100ull + num_descs;
        out->Alignment = 131072ull;
        return out;
    }
    // PC slot 80, ID3D12Device12::GetResourceAllocationInfo3: six explicit arguments, the last two on the stack.
    static D3D12_RESOURCE_ALLOCATION_INFO* WINAPI get_alloc_info3(MockDevice* self, D3D12_RESOURCE_ALLOCATION_INFO* out,
                                                                  UINT visible_mask, UINT num_descs,
                                                                  const D3D12_RESOURCE_DESC1* descs,
                                                                  const UINT32* num_castable,
                                                                  const DXGI_FORMAT* const* castable,
                                                                  D3D12_RESOURCE_ALLOCATION_INFO1* info1) {
        ++self->slot80_calls;
        self->last_visible_mask = visible_mask;
        self->last_num_descs = num_descs;
        self->last_descs = descs;
        self->last_num_castable = num_castable;
        self->last_castable = castable;
        self->last_info1 = info1;
        if (info1) {
            info1->Offset = 0x3000ull;
            info1->Alignment = 65536ull;
            info1->SizeInBytes = 0x440000ull;
        }
        out->SizeInBytes = 0x440000ull + static_cast<UINT64>(visible_mask) * 0x100ull + num_descs;
        out->Alignment = 65536ull;
        return out;
    }
    static std::uint64_t WINAPI unused() { return 0; }

    static void** table() {
        static void* vt[81] = {};  // slots past the interface level QueryInterface answers are never reached
        if (!vt[0]) {
            for (void*& slot : vt) slot = reinterpret_cast<void*>(&unused);
            vt[0] = reinterpret_cast<void*>(&qi);
            vt[1] = reinterpret_cast<void*>(&add_ref);
            vt[2] = reinterpret_cast<void*>(&release);
            vt[8] = reinterpret_cast<void*>(&create_command_queue);
            vt[12] = reinterpret_cast<void*>(&create_command_list);
            vt[14] = reinterpret_cast<void*>(&create_descriptor_heap);
            vt[18] = reinterpret_cast<void*>(&create_srv);
            vt[25] = reinterpret_cast<void*>(&get_alloc_info);
            vt[26] = reinterpret_cast<void*>(&get_custom_heap_props);
            vt[27] = reinterpret_cast<void*>(&create_committed_resource);
            vt[28] = reinterpret_cast<void*>(&create_memory_heap);
            vt[29] = reinterpret_cast<void*>(&create_placed_resource);
            vt[43] = reinterpret_cast<void*>(&get_adapter_luid);
            vt[56] = reinterpret_cast<void*>(&get_alloc_info1);
            vt[68] = reinterpret_cast<void*>(&get_alloc_info2);
            vt[80] = reinterpret_cast<void*>(&get_alloc_info3);
        }
        return vt;
    }

    MockDevice() : vtable(table()) {}
};

template <typename T>
void poison(T& value) {
    std::memset(&value, 0xA5, sizeof(value));
}

// ---- Slot 80 with RECITY_XS_WAIT_EVENT_SLOT moved (own process: the routes and the vtable are built once) ----------
//
// The route moves to 98, so slot 80 is PC GetResourceAllocationInfo3 again and must go through the struct-return
// thunk: forwarded in both orders on an ID3D12Device12, refused with SizeInBytes = UINT64_MAX on an ID3D12Device8.
using Alloc3Msvc = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*, D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT,
                                                            const D3D12_RESOURCE_DESC1*, const UINT32*,
                                                            const DXGI_FORMAT* const*,
                                                            D3D12_RESOURCE_ALLOCATION_INFO1*);
using Alloc3Xbox = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT,
                                                            const D3D12_RESOURCE_DESC1*, const UINT32*,
                                                            const DXGI_FORMAT* const*,
                                                            D3D12_RESOURCE_ALLOCATION_INFO1*);
using WaitFn = std::uint64_t(WINAPI*)(void*, std::uint64_t, std::uint64_t, std::uint64_t, std::uint64_t,
                                      std::uint64_t);

ID3D12Device* make_proxy(bool device12, MockDevice*& mock) {
    g_device12 = device12;
    mock = new MockDevice();
    ID3D12Device* proxy = nullptr;
    const HRESULT hr = rt::d3d12_xs::create_device_proxy(reinterpret_cast<ID3D12Device*>(mock),
                                                         __uuidof(ID3D12Device), reinterpret_cast<void**>(&proxy));
    if (FAILED(hr) || !proxy) {
        MockDevice::release(mock);
        return nullptr;
    }
    return proxy;
}

HRESULT call_wait_event(void** vtbl, unsigned slot, void* proxy, std::uint64_t* token) {
    return static_cast<HRESULT>(static_cast<std::uint32_t>(
        reinterpret_cast<WaitFn>(vtbl[slot])(proxy, 0, 0, 0, 0, reinterpret_cast<std::uint64_t>(token))));
}

int run_wait_event_moved() {
    if (!SetEnvironmentVariableA("RECITY_XS_WAIT_EVENT_SLOT", "98")) return 1;
    check(rt::d3d12_xs::device_slot_overridden(80) && rt::d3d12_xs::device_slot_overridden(98),
          "slot 80 (struct-return thunk) and slot 98 (moved WaitFrameEventX) are marked overridden");

    D3D12_RESOURCE_DESC1 desc1{};
    const UINT32 num_castable[1] = {2};
    const DXGI_FORMAT formats[2] = {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB};
    const DXGI_FORMAT* const castable[1] = {formats};

    // ID3D12Device12: forwarded with all six arguments in place, in both orders.
    {
        MockDevice* mock = nullptr;
        ID3D12Device* proxy = make_proxy(true, mock);
        check(proxy && rt::d3d12_xs::device_proxy_slot_count(proxy) == 81, "MockDevice exposes 81 slots (Device12)");
        if (!proxy) return 1;
        void** vtbl = *reinterpret_cast<void***>(proxy);
        D3D12_RESOURCE_ALLOCATION_INFO out{};
        D3D12_RESOURCE_ALLOCATION_INFO1 info1{};
        poison(out);
        poison(info1);
        auto* ret = reinterpret_cast<Alloc3Msvc>(vtbl[80])(proxy, &out, 0x2, 1, &desc1, num_castable, castable, &info1);
        check(ret == &out && out.SizeInBytes == 0x440201ull && out.Alignment == 65536ull &&
                  info1.Offset == 0x3000ull && mock->last_descs == &desc1 && mock->last_num_castable == num_castable &&
                  mock->last_castable == castable && mock->last_info1 == &info1,
              "slot 80 (GetResourceAllocationInfo3, route moved) works with MSVC convention");
        poison(out);
        poison(info1);
        ret = reinterpret_cast<Alloc3Xbox>(vtbl[80])(&out, proxy, 0x6, 1, &desc1, num_castable, castable, &info1);
        check(ret == &out && out.SizeInBytes == 0x440601ull && out.Alignment == 65536ull &&
                  info1.Offset == 0x3000ull && mock->last_descs == &desc1 && mock->last_num_castable == num_castable &&
                  mock->last_castable == castable && mock->last_info1 == &info1,
              "slot 80 (GetResourceAllocationInfo3, route moved) works with Xbox convention");
        check(mock->slot80_calls == 2, "slot 80 reached the PC method twice");

        // The moved route answers at 98 (beyond the PC table, so nothing reaches the mock).
        std::uint64_t token = 0;
        check(call_wait_event(vtbl, 98, proxy, &token) == S_OK && token != 0,
              "slot 98 answers WaitFrameEventX with a non-zero token");
        proxy->Release();
    }

    // ID3D12Device8: slot 80 is past the PC table; the buffer gets the D3D12 failure value, in both orders.
    {
        MockDevice* mock = nullptr;
        ID3D12Device* proxy = make_proxy(false, mock);
        check(proxy && rt::d3d12_xs::device_proxy_slot_count(proxy) == 73, "MockDevice exposes 73 slots (Device8)");
        if (!proxy) return 1;
        void** vtbl = *reinterpret_cast<void***>(proxy);
        D3D12_RESOURCE_ALLOCATION_INFO out{};
        poison(out);
        auto* ret = reinterpret_cast<Alloc3Msvc>(vtbl[80])(proxy, &out, 0, 1, &desc1, nullptr, nullptr, nullptr);
        check(ret == &out && out.SizeInBytes == UINT64_MAX && out.Alignment == 0,
              "slot 80 past an ID3D12Device8 table answers SizeInBytes = UINT64_MAX (MSVC convention)");
        poison(out);
        ret = reinterpret_cast<Alloc3Xbox>(vtbl[80])(&out, proxy, 0, 1, &desc1, nullptr, nullptr, nullptr);
        check(ret == &out && out.SizeInBytes == UINT64_MAX && out.Alignment == 0,
              "slot 80 past an ID3D12Device8 table answers SizeInBytes = UINT64_MAX (Xbox convention)");
        check(mock->slot80_calls == 0, "the refused slot 80 never reaches the PC device");
        proxy->Release();
    }

    std::printf("\n%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--wait-event-moved") == 0) return run_wait_event_moved();
    if (argc != 1) return 2;

    auto* mock_dev = new MockDevice();
    ID3D12Device* dev_proxy = nullptr;
    HRESULT hr = rt::d3d12_xs::create_device_proxy(reinterpret_cast<ID3D12Device*>(mock_dev), __uuidof(ID3D12Device),
                                                   reinterpret_cast<void**>(&dev_proxy));
    check(SUCCEEDED(hr) && dev_proxy != nullptr && rt::d3d12_xs::is_device_proxy(dev_proxy),
          "create_device_proxy wraps MockDevice");
    if (!dev_proxy) {
        MockDevice::release(mock_dev);
        return 1;
    }
    check(rt::d3d12_xs::device_proxy_slot_count(dev_proxy) == 73, "MockDevice exposes 73 slots (ID3D12Device8)");
    check(rt::d3d12_xs::device_slot_overridden(25) && rt::d3d12_xs::device_slot_overridden(26) &&
              rt::d3d12_xs::device_slot_overridden(43) && rt::d3d12_xs::device_slot_overridden(56) &&
              rt::d3d12_xs::device_slot_overridden(68),
          "device slots 25, 26, 43, 56 and 68 are marked overridden");
    check(rt::d3d12_xs::heap_slot_overridden(8), "heap slot 8 is marked overridden");

    // Slot 80 with the default routes: the public HLE's WaitFrameEventX, not the struct-return thunk (PC
    // GetResourceAllocationInfo3), even though the mock's table stops at 73.
    {
        std::uint64_t token = 0;
        void** vtbl = *reinterpret_cast<void***>(dev_proxy);
        check(rt::d3d12_xs::device_slot_overridden(80) && call_wait_event(vtbl, 80, dev_proxy, &token) == S_OK &&
                  token != 0 && mock_dev->slot80_calls == 0,
              "slot 80 is WaitFrameEventX by default (route not moved)");
    }

    // Create a heap proxy (slot 14) and a queue proxy (slot 8).
    D3D12_DESCRIPTOR_HEAP_DESC want_heap_desc{};
    want_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    want_heap_desc.NumDescriptors = 42;
    want_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    want_heap_desc.NodeMask = 0x3;
    ID3D12DescriptorHeap* heap_proxy = nullptr;
    hr = dev_proxy->CreateDescriptorHeap(&want_heap_desc, __uuidof(ID3D12DescriptorHeap),
                                         reinterpret_cast<void**>(&heap_proxy));
    check(SUCCEEDED(hr) && heap_proxy && rt::d3d12_xs::is_heap_proxy(heap_proxy), "slot 14 creates heap proxy");

    D3D12_COMMAND_QUEUE_DESC want_queue_desc{};
    want_queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COMPUTE;
    want_queue_desc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    want_queue_desc.Flags = D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    want_queue_desc.NodeMask = 0x5;
    ID3D12CommandQueue* queue_proxy = nullptr;
    hr = dev_proxy->CreateCommandQueue(&want_queue_desc, __uuidof(ID3D12CommandQueue),
                                       reinterpret_cast<void**>(&queue_proxy));
    check(SUCCEEDED(hr) && queue_proxy && rt::d3d12_xs::is_queue_proxy(queue_proxy), "slot 8 creates queue proxy");

    rt::d3d12_xs::reset_device_proxy_stats();

    void** dev_vtbl = *reinterpret_cast<void***>(dev_proxy);
    D3D12_RESOURCE_DESC res_desc{};
    D3D12_RESOURCE_DESC1 res_desc1{};

    // ---- Device slot 25: GetResourceAllocationInfo(visibleMask, numResourceDescs, pResourceDescs) ---------------
    {
        using MsvcFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*, D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT,
                                                                const D3D12_RESOURCE_DESC*);
        using XboxFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT,
                                                                const D3D12_RESOURCE_DESC*);
        auto msvc_fn = reinterpret_cast<MsvcFn>(dev_vtbl[25]);
        auto xbox_fn = reinterpret_cast<XboxFn>(dev_vtbl[25]);

        D3D12_RESOURCE_ALLOCATION_INFO out{};
        poison(out);
        auto* ret = msvc_fn(dev_proxy, &out, 0x3, 7, &res_desc);
        check(ret == &out && out.SizeInBytes == 0x110307ull && out.Alignment == 65536ull &&
                  mock_dev->last_visible_mask == 0x3 && mock_dev->last_num_descs == 7 &&
                  mock_dev->last_descs == &res_desc,
              "device slot 25 (GetResourceAllocationInfo) works with MSVC convention");

        poison(out);
        ret = xbox_fn(&out, dev_proxy, 0x5, 9, &res_desc);
        check(ret == &out && out.SizeInBytes == 0x110509ull && out.Alignment == 65536ull &&
                  mock_dev->last_visible_mask == 0x5 && mock_dev->last_num_descs == 9 &&
                  mock_dev->last_descs == &res_desc,
              "device slot 25 (GetResourceAllocationInfo) works with Xbox convention");
        check(mock_dev->slot25_calls == 2 && rt::d3d12_xs::device_slot_hits(25) == 2,
              "device slot 25 hit count matches both calls");
    }

    // ---- Device slot 26: GetCustomHeapProperties(nodeMask, heapType) --------------------------------------------
    {
        using MsvcFn = D3D12_HEAP_PROPERTIES*(WINAPI*)(void*, D3D12_HEAP_PROPERTIES*, UINT, D3D12_HEAP_TYPE);
        using XboxFn = D3D12_HEAP_PROPERTIES*(WINAPI*)(D3D12_HEAP_PROPERTIES*, void*, UINT, D3D12_HEAP_TYPE);
        auto msvc_fn = reinterpret_cast<MsvcFn>(dev_vtbl[26]);
        auto xbox_fn = reinterpret_cast<XboxFn>(dev_vtbl[26]);

        D3D12_HEAP_PROPERTIES out{};
        poison(out);
        auto* ret = msvc_fn(dev_proxy, &out, 0x1, D3D12_HEAP_TYPE_UPLOAD);
        check(ret == &out && out.Type == D3D12_HEAP_TYPE_CUSTOM &&
                  out.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE &&
                  out.MemoryPoolPreference == D3D12_MEMORY_POOL_L0 && out.CreationNodeMask == 0x1 &&
                  out.VisibleNodeMask == static_cast<UINT>(D3D12_HEAP_TYPE_UPLOAD),
              "device slot 26 (GetCustomHeapProperties) works with MSVC convention");

        poison(out);
        ret = xbox_fn(&out, dev_proxy, 0x7, D3D12_HEAP_TYPE_READBACK);
        check(ret == &out && out.Type == D3D12_HEAP_TYPE_CUSTOM &&
                  out.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_WRITE_COMBINE &&
                  out.MemoryPoolPreference == D3D12_MEMORY_POOL_L0 && out.CreationNodeMask == 0x7 &&
                  out.VisibleNodeMask == static_cast<UINT>(D3D12_HEAP_TYPE_READBACK),
              "device slot 26 (GetCustomHeapProperties) works with Xbox convention");
        check(mock_dev->slot26_calls == 2 && rt::d3d12_xs::device_slot_hits(26) == 2,
              "device slot 26 hit count matches both calls");
    }

    // ---- Device slot 43: GetAdapterLuid() (8-byte LUID: MSVC hidden-pointer in RDX vs Xbox value in RAX) --------
    {
        using MsvcFn = LUID*(WINAPI*)(void*, LUID*);
        using XboxFn = std::uint64_t(WINAPI*)(void*, void*);
        auto msvc_fn = reinterpret_cast<MsvcFn>(dev_vtbl[43]);
        auto xbox_fn = reinterpret_cast<XboxFn>(dev_vtbl[43]);

        LUID out{};
        poison(out);
        LUID* ret = msvc_fn(dev_proxy, &out);
        check(ret == &out && out.LowPart == mock_dev->adapter_luid.LowPart &&
                  out.HighPart == mock_dev->adapter_luid.HighPart,
              "device slot 43 (GetAdapterLuid) works with MSVC convention (this in RCX, LUID* in RDX)");

        // Xbox convention: this in RCX, no out-buffer in RDX -> 8-byte LUID returned directly in RAX.
        const std::uint64_t raw = xbox_fn(dev_proxy, nullptr);
        LUID xbox_luid{};
        std::memcpy(&xbox_luid, &raw, sizeof(xbox_luid));
        check(xbox_luid.LowPart == mock_dev->adapter_luid.LowPart &&
                  xbox_luid.HighPart == mock_dev->adapter_luid.HighPart,
              "device slot 43 (GetAdapterLuid) works with Xbox convention (this in RCX, LUID in RAX)");
        check(mock_dev->slot43_calls == 2 && rt::d3d12_xs::device_slot_hits(43) == 2,
              "device slot 43 hit count matches both calls");
    }

    // ---- Device slot 56: GetResourceAllocationInfo1(visibleMask, numDescs, pDescs, pInfo1) ----------------------
    {
        using MsvcFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*, D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT,
                                                                const D3D12_RESOURCE_DESC*,
                                                                D3D12_RESOURCE_ALLOCATION_INFO1*);
        using XboxFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT,
                                                                const D3D12_RESOURCE_DESC*,
                                                                D3D12_RESOURCE_ALLOCATION_INFO1*);
        auto msvc_fn = reinterpret_cast<MsvcFn>(dev_vtbl[56]);
        auto xbox_fn = reinterpret_cast<XboxFn>(dev_vtbl[56]);

        D3D12_RESOURCE_ALLOCATION_INFO out{};
        D3D12_RESOURCE_ALLOCATION_INFO1 info1{};
        poison(out);
        poison(info1);
        auto* ret = msvc_fn(dev_proxy, &out, 0x2, 4, &res_desc, &info1);
        check(ret == &out && out.SizeInBytes == 0x220204ull && out.Alignment == 4096ull &&
                  info1.Offset == 0x1000ull && info1.SizeInBytes == 0x220000ull &&
                  mock_dev->last_descs == &res_desc && mock_dev->last_info1 == &info1,
              "device slot 56 (GetResourceAllocationInfo1) works with MSVC convention");

        poison(out);
        poison(info1);
        ret = xbox_fn(&out, dev_proxy, 0x6, 8, &res_desc, &info1);
        check(ret == &out && out.SizeInBytes == 0x220608ull && out.Alignment == 4096ull &&
                  info1.Offset == 0x1000ull && info1.SizeInBytes == 0x220000ull &&
                  mock_dev->last_descs == &res_desc && mock_dev->last_info1 == &info1,
              "device slot 56 (GetResourceAllocationInfo1) works with Xbox convention");
        check(mock_dev->slot56_calls == 2 && rt::d3d12_xs::device_slot_hits(56) == 2,
              "device slot 56 hit count matches both calls");
    }

    // ---- Device slot 68: GetResourceAllocationInfo2(visibleMask, numDescs, pDescs1, pInfo1) ---------------------
    {
        using MsvcFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*, D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT,
                                                                const D3D12_RESOURCE_DESC1*,
                                                                D3D12_RESOURCE_ALLOCATION_INFO1*);
        using XboxFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(D3D12_RESOURCE_ALLOCATION_INFO*, void*, UINT, UINT,
                                                                const D3D12_RESOURCE_DESC1*,
                                                                D3D12_RESOURCE_ALLOCATION_INFO1*);
        auto msvc_fn = reinterpret_cast<MsvcFn>(dev_vtbl[68]);
        auto xbox_fn = reinterpret_cast<XboxFn>(dev_vtbl[68]);

        D3D12_RESOURCE_ALLOCATION_INFO out{};
        D3D12_RESOURCE_ALLOCATION_INFO1 info1{};
        poison(out);
        poison(info1);
        auto* ret = msvc_fn(dev_proxy, &out, 0x4, 3, &res_desc1, &info1);
        check(ret == &out && out.SizeInBytes == 0x330403ull && out.Alignment == 131072ull &&
                  info1.Offset == 0x2000ull && info1.SizeInBytes == 0x330000ull &&
                  mock_dev->last_descs == &res_desc1 && mock_dev->last_info1 == &info1,
              "device slot 68 (GetResourceAllocationInfo2) works with MSVC convention");

        poison(out);
        poison(info1);
        ret = xbox_fn(&out, dev_proxy, 0x8, 5, &res_desc1, &info1);
        check(ret == &out && out.SizeInBytes == 0x330805ull && out.Alignment == 131072ull &&
                  info1.Offset == 0x2000ull && info1.SizeInBytes == 0x330000ull &&
                  mock_dev->last_descs == &res_desc1 && mock_dev->last_info1 == &info1,
              "device slot 68 (GetResourceAllocationInfo2) works with Xbox convention");
        check(mock_dev->slot68_calls == 2 && rt::d3d12_xs::device_slot_hits(68) == 2,
              "device slot 68 hit count matches both calls");
    }

    // ---- Heap slot 8: ID3D12DescriptorHeap::GetDesc() -----------------------------------------------------------
    if (heap_proxy) {
        void** heap_vtbl = *reinterpret_cast<void***>(heap_proxy);
        using MsvcFn = D3D12_DESCRIPTOR_HEAP_DESC*(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_DESC*);
        using XboxFn = D3D12_DESCRIPTOR_HEAP_DESC*(WINAPI*)(D3D12_DESCRIPTOR_HEAP_DESC*, void*);
        auto msvc_fn = reinterpret_cast<MsvcFn>(heap_vtbl[8]);
        auto xbox_fn = reinterpret_cast<XboxFn>(heap_vtbl[8]);

        D3D12_DESCRIPTOR_HEAP_DESC out{};
        poison(out);
        auto* ret = msvc_fn(heap_proxy, &out);
        check(ret == &out && std::memcmp(&out, &want_heap_desc, sizeof(out)) == 0,
              "heap slot 8 (GetDesc) works with MSVC convention");

        poison(out);
        ret = xbox_fn(&out, heap_proxy);
        check(ret == &out && std::memcmp(&out, &want_heap_desc, sizeof(out)) == 0,
              "heap slot 8 (GetDesc) works with Xbox convention");
        check(rt::d3d12_xs::heap_slot_hits(8) == 2, "heap slot 8 hit count matches both calls");
        heap_proxy->Release();
    }

    // ---- Queue slot 18: ID3D12CommandQueue::GetDesc() -----------------------------------------------------------
    if (queue_proxy) {
        void** queue_vtbl = *reinterpret_cast<void***>(queue_proxy);
        using MsvcFn = D3D12_COMMAND_QUEUE_DESC*(WINAPI*)(void*, D3D12_COMMAND_QUEUE_DESC*);
        using XboxFn = D3D12_COMMAND_QUEUE_DESC*(WINAPI*)(D3D12_COMMAND_QUEUE_DESC*, void*);
        auto msvc_fn = reinterpret_cast<MsvcFn>(queue_vtbl[18]);
        auto xbox_fn = reinterpret_cast<XboxFn>(queue_vtbl[18]);

        D3D12_COMMAND_QUEUE_DESC out{};
        poison(out);
        auto* ret = msvc_fn(queue_proxy, &out);
        check(ret == &out && std::memcmp(&out, &want_queue_desc, sizeof(out)) == 0,
              "queue slot 18 (GetDesc) works with MSVC convention");

        poison(out);
        ret = xbox_fn(&out, queue_proxy);
        check(ret == &out && std::memcmp(&out, &want_queue_desc, sizeof(out)) == 0,
              "queue slot 18 (GetDesc) works with Xbox convention");
        check(rt::d3d12_xs::queue_slot_hits(18) == 2, "queue slot 18 hit count matches both calls");
        queue_proxy->Release();
    }

    // ---- Memory heap slot 8 (ID3D12Heap::GetDesc) & Resource slot 10 (ID3D12Resource::GetDesc) ------------------
    D3D12_HEAP_DESC want_mem_heap_desc{};
    want_mem_heap_desc.SizeInBytes = 0x400000ull;
    want_mem_heap_desc.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    want_mem_heap_desc.Properties.CreationNodeMask = 1;
    want_mem_heap_desc.Properties.VisibleNodeMask = 1;
    want_mem_heap_desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    want_mem_heap_desc.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    ID3D12Heap* mem_heap_proxy = nullptr;
    hr = dev_proxy->CreateHeap(&want_mem_heap_desc, __uuidof(ID3D12Heap), reinterpret_cast<void**>(&mem_heap_proxy));
    check(SUCCEEDED(hr) && mem_heap_proxy && rt::d3d12_xs::is_memory_heap_proxy(mem_heap_proxy),
          "slot 28 (CreateHeap) creates a memory heap proxy");

    if (mem_heap_proxy) {
        void** mem_heap_vtbl = *reinterpret_cast<void***>(mem_heap_proxy);
        using MsvcFn = D3D12_HEAP_DESC*(WINAPI*)(void*, D3D12_HEAP_DESC*);
        using XboxFn = D3D12_HEAP_DESC*(WINAPI*)(D3D12_HEAP_DESC*, void*);
        auto msvc_fn = reinterpret_cast<MsvcFn>(mem_heap_vtbl[8]);
        auto xbox_fn = reinterpret_cast<XboxFn>(mem_heap_vtbl[8]);

        D3D12_HEAP_DESC out{};
        poison(out);
        auto* ret = msvc_fn(mem_heap_proxy, &out);
        check(ret == &out && std::memcmp(&out, &want_mem_heap_desc, sizeof(out)) == 0,
              "ID3D12Heap slot 8 (GetDesc) works with MSVC convention");

        poison(out);
        ret = xbox_fn(&out, mem_heap_proxy);
        check(ret == &out && std::memcmp(&out, &want_mem_heap_desc, sizeof(out)) == 0,
              "ID3D12Heap slot 8 (GetDesc) works with Xbox convention");
        check(rt::d3d12_xs::memory_heap_slot_hits(8) == 2, "ID3D12Heap slot 8 hit count matches both calls");

        ID3D12Device* owner = nullptr;
        check(SUCCEEDED(mem_heap_proxy->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&owner))) &&
                  owner == dev_proxy,
              "ID3D12Heap::GetDevice returns the device proxy");
        if (owner) owner->Release();

        // CreatePlacedResource (slot 29) must unwrap mem_heap_proxy and wrap the returned ID3D12Resource.
        D3D12_RESOURCE_DESC want_res_desc{};
        want_res_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        want_res_desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
        want_res_desc.Width = 0x20000ull;
        want_res_desc.Height = 1;
        want_res_desc.DepthOrArraySize = 1;
        want_res_desc.MipLevels = 1;
        want_res_desc.Format = DXGI_FORMAT_UNKNOWN;
        want_res_desc.SampleDesc = {1, 0};
        want_res_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        want_res_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ID3D12Resource* res_proxy = nullptr;
        hr = dev_proxy->CreatePlacedResource(mem_heap_proxy, 0, &want_res_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             __uuidof(ID3D12Resource), reinterpret_cast<void**>(&res_proxy));
        check(SUCCEEDED(hr) && res_proxy && rt::d3d12_xs::is_resource_proxy(res_proxy),
              "slot 29 (CreatePlacedResource) creates a resource proxy");
        check(mock_dev->last_placed_heap == rt::d3d12_xs::memory_heap_proxy_real_heap(mem_heap_proxy),
              "slot 29 unwraps the memory heap proxy before calling the real device");

        if (res_proxy) {
            void** res_vtbl = *reinterpret_cast<void***>(res_proxy);
            using ResMsvcFn = D3D12_RESOURCE_DESC*(WINAPI*)(void*, D3D12_RESOURCE_DESC*);
            using ResXboxFn = D3D12_RESOURCE_DESC*(WINAPI*)(D3D12_RESOURCE_DESC*, void*);
            auto res_msvc = reinterpret_cast<ResMsvcFn>(res_vtbl[10]);
            auto res_xbox = reinterpret_cast<ResXboxFn>(res_vtbl[10]);

            D3D12_RESOURCE_DESC res_out{};
            poison(res_out);
            auto* res_ret = res_msvc(res_proxy, &res_out);
            check(res_ret == &res_out && std::memcmp(&res_out, &want_res_desc, sizeof(res_out)) == 0,
                  "ID3D12Resource slot 10 (GetDesc) works with MSVC convention");

            poison(res_out);
            res_ret = res_xbox(&res_out, res_proxy);
            check(res_ret == &res_out && std::memcmp(&res_out, &want_res_desc, sizeof(res_out)) == 0,
                  "ID3D12Resource slot 10 (GetDesc) works with Xbox convention");
            check(rt::d3d12_xs::resource_slot_hits(10) == 2, "ID3D12Resource slot 10 hit count matches both calls");

            ID3D12Device* res_owner = nullptr;
            check(SUCCEEDED(res_proxy->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&res_owner))) &&
                      res_owner == dev_proxy,
                  "ID3D12Resource::GetDevice returns the device proxy");
            if (res_owner) res_owner->Release();

            // CreateShaderResourceView (slot 18) must unwrap res_proxy.
            D3D12_CPU_DESCRIPTOR_HANDLE dummy_cpu{0x1234};
            dev_proxy->CreateShaderResourceView(res_proxy, nullptr, dummy_cpu);
            check(mock_dev->last_srv_resource == rt::d3d12_xs::resource_proxy_real_resource(res_proxy),
                  "slot 18 (CreateShaderResourceView) unwraps the resource proxy");

            // Out-of-vtable call: res_proxy wraps a base ID3D12Resource (15 slots), so slot 16 (GetDesc1) is beyond
            // its vtable and must zero the return buffer in both conventions without crashing.
            using Res1MsvcFn = D3D12_RESOURCE_DESC1*(WINAPI*)(void*, D3D12_RESOURCE_DESC1*);
            using Res1XboxFn = D3D12_RESOURCE_DESC1*(WINAPI*)(D3D12_RESOURCE_DESC1*, void*);
            auto res1_msvc = reinterpret_cast<Res1MsvcFn>(res_vtbl[16]);
            auto res1_xbox = reinterpret_cast<Res1XboxFn>(res_vtbl[16]);
            const D3D12_RESOURCE_DESC1 zero_desc1{};

            D3D12_RESOURCE_DESC1 beyond_out{};
            poison(beyond_out);
            auto* beyond_ret = res1_msvc(res_proxy, &beyond_out);
            check(beyond_ret == &beyond_out && std::memcmp(&beyond_out, &zero_desc1, sizeof(beyond_out)) == 0,
                  "ID3D12Resource slot 16 (GetDesc1) beyond 15-slot vtable zeroes buffer (MSVC convention)");

            poison(beyond_out);
            beyond_ret = res1_xbox(&beyond_out, res_proxy);
            check(beyond_ret == &beyond_out && std::memcmp(&beyond_out, &zero_desc1, sizeof(beyond_out)) == 0,
                  "ID3D12Resource slot 16 (GetDesc1) beyond 15-slot vtable zeroes buffer (Xbox convention)");

            // ID3D12Resource2 (17 slots) via CreateCommittedResource (slot 27): slot 16 (GetDesc1) works in both ABIs.
            D3D12_HEAP_PROPERTIES default_hp{};
            default_hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            ID3D12Resource* res2_proxy = nullptr;
            hr = dev_proxy->CreateCommittedResource(&default_hp, D3D12_HEAP_FLAG_NONE, &want_res_desc,
                                                    D3D12_RESOURCE_STATE_COMMON, nullptr, __uuidof(ID3D12Resource2),
                                                    reinterpret_cast<void**>(&res2_proxy));
            check(SUCCEEDED(hr) && res2_proxy && rt::d3d12_xs::is_resource_proxy(res2_proxy) &&
                      rt::d3d12_xs::resource_proxy_slot_count(res2_proxy) == 17,
                  "slot 27 (CreateCommittedResource) creates a 17-slot ID3D12Resource2 proxy");

            if (res2_proxy) {
                void** res2_vtbl = *reinterpret_cast<void***>(res2_proxy);
                auto r2_msvc = reinterpret_cast<Res1MsvcFn>(res2_vtbl[16]);
                auto r2_xbox = reinterpret_cast<Res1XboxFn>(res2_vtbl[16]);

                D3D12_RESOURCE_DESC1 out1{};
                poison(out1);
                auto* ret1 = r2_msvc(res2_proxy, &out1);
                check(ret1 == &out1 && out1.Width == want_res_desc.Width &&
                          out1.SamplerFeedbackMipRegion.Width == 4 && out1.SamplerFeedbackMipRegion.Height == 8,
                      "ID3D12Resource2 slot 16 (GetDesc1) works with MSVC convention");

                poison(out1);
                ret1 = r2_xbox(&out1, res2_proxy);
                check(ret1 == &out1 && out1.Width == want_res_desc.Width &&
                          out1.SamplerFeedbackMipRegion.Width == 4 && out1.SamplerFeedbackMipRegion.Height == 8,
                      "ID3D12Resource2 slot 16 (GetDesc1) works with Xbox convention");

                // QueueProxy slots 8 (UpdateTileMappings) and 9 (CopyTileMappings) must unwrap Resource/Heap proxies.
                ID3D12CommandQueue* tile_q = nullptr;
                hr = dev_proxy->CreateCommandQueue(&want_queue_desc, __uuidof(ID3D12CommandQueue),
                                                   reinterpret_cast<void**>(&tile_q));
                if (SUCCEEDED(hr) && tile_q) {
                    auto* mock_q = reinterpret_cast<MockQueue*>(rt::d3d12_xs::queue_proxy_real_queue(tile_q));
                    tile_q->UpdateTileMappings(res_proxy, 0, nullptr, nullptr, mem_heap_proxy, 0, nullptr, nullptr,
                                               nullptr, D3D12_TILE_MAPPING_FLAG_NONE);
                    check(mock_q->last_tile_res == rt::d3d12_xs::resource_proxy_real_resource(res_proxy) &&
                              mock_q->last_tile_heap == rt::d3d12_xs::memory_heap_proxy_real_heap(mem_heap_proxy),
                          "QueueProxy slot 8 (UpdateTileMappings) unwraps resource and memory heap proxies");

                    tile_q->CopyTileMappings(res_proxy, nullptr, res2_proxy, nullptr, nullptr,
                                             D3D12_TILE_MAPPING_FLAG_NONE);
                    check(mock_q->last_copy_dst == rt::d3d12_xs::resource_proxy_real_resource(res_proxy) &&
                              mock_q->last_copy_src == rt::d3d12_xs::resource_proxy_real_resource(res2_proxy),
                          "QueueProxy slot 9 (CopyTileMappings) unwraps dst and src resource proxies");
                    tile_q->Release();
                }

                // ListProxy (created via CreateCommandListX slot 73) must unwrap Resource proxies across copy/resolve/barrier.
                using CreateListXFn = HRESULT(WINAPI*)(void*, const void*, void*, void*, const IID*, void**);
                struct XboxListDesc {
                    UINT type;
                    UINT unused;
                } list_desc{D3D12_COMMAND_LIST_TYPE_DIRECT, 0};
                const IID iid_list = __uuidof(ID3D12GraphicsCommandList);
                void* dummy_alloc = nullptr;
                ID3D12GraphicsCommandList* list_proxy = nullptr;
                hr = reinterpret_cast<CreateListXFn>(dev_vtbl[73])(
                    dev_proxy, &list_desc, &dummy_alloc, nullptr, &iid_list,
                    reinterpret_cast<void**>(&list_proxy));
                check(SUCCEEDED(hr) && list_proxy && rt::d3d12_xs::is_command_list_proxy(list_proxy),
                      "slot 73 (CreateCommandListX) creates a command list proxy");
                if (list_proxy) {
                    auto* mock_list = reinterpret_cast<MockList*>(rt::d3d12_xs::command_list_proxy_real_list(list_proxy));
                    ID3D12Resource* real_res = rt::d3d12_xs::resource_proxy_real_resource(res_proxy);
                    ID3D12Resource* real_res2 = rt::d3d12_xs::resource_proxy_real_resource(res2_proxy);

                    list_proxy->CopyBufferRegion(res_proxy, 0, res2_proxy, 0, 64);
                    check(mock_list->last_buf_dst == real_res && mock_list->last_buf_src == real_res2,
                          "ListProxy slot 15 (CopyBufferRegion) unwraps dst and src resource proxies");

                    D3D12_TEXTURE_COPY_LOCATION dst_loc{};
                    dst_loc.pResource = res_proxy;
                    D3D12_TEXTURE_COPY_LOCATION src_loc{};
                    src_loc.pResource = res2_proxy;
                    list_proxy->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
                    check(mock_list->last_tex_dst == real_res && mock_list->last_tex_src == real_res2,
                          "ListProxy slot 16 (CopyTextureRegion) unwraps D3D12_TEXTURE_COPY_LOCATION pResource");

                    list_proxy->CopyResource(res_proxy, res2_proxy);
                    check(mock_list->last_copy_dst == real_res && mock_list->last_copy_src == real_res2,
                          "ListProxy slot 17 (CopyResource) unwraps dst and src resource proxies");

                    list_proxy->ResolveSubresource(res_proxy, 0, res2_proxy, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
                    check(mock_list->last_resolve_dst == real_res && mock_list->last_resolve_src == real_res2,
                          "ListProxy slot 19 (ResolveSubresource) unwraps dst and src resource proxies");

                    D3D12_RESOURCE_BARRIER barriers[3]{};
                    barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barriers[0].Transition.pResource = res_proxy;
                    barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
                    barriers[1].Aliasing.pResourceBefore = res_proxy;
                    barriers[1].Aliasing.pResourceAfter = res2_proxy;
                    barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    barriers[2].UAV.pResource = res2_proxy;
                    list_proxy->ResourceBarrier(3, barriers);
                    check(mock_list->last_barrier_trans == real_res &&
                              mock_list->last_barrier_alias_before == real_res &&
                              mock_list->last_barrier_alias_after == real_res2 &&
                              mock_list->last_barrier_uav == real_res2,
                          "ListProxy slot 26 (ResourceBarrier) unwraps transition, aliasing and UAV resource proxies");

                    list_proxy->Release();
                }
                res2_proxy->Release();
            }

            res_proxy->Release();
        }
        mem_heap_proxy->Release();
    }

    // ---- Guard rails: a buffer that starts with the proxy vtable, and a call with no proxy at all -----------------
    //
    // `Holder` is a return buffer followed by room, so the live-proxy probe's reads (the device proxy's `real` at +8
    // and `real_vtable` at +16) stay inside the test's own memory.
    {
        struct alignas(16) Holder {
            std::uint64_t words[4];
        };
        static_assert(sizeof(D3D12_RESOURCE_ALLOCATION_INFO) == 16, "the allocation info fills words[0..1]");
        using MsvcFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*, void*, UINT, UINT, const D3D12_RESOURCE_DESC*);
        using XboxFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*, void*, UINT, UINT, const D3D12_RESOURCE_DESC*);
        auto msvc_fn = reinterpret_cast<MsvcFn>(dev_vtbl[25]);
        auto xbox_fn = reinterpret_cast<XboxFn>(dev_vtbl[25]);
        const auto proxy_vtable = reinterpret_cast<std::uint64_t>(dev_vtbl);
        const auto as_info = [](Holder& h) { return reinterpret_cast<D3D12_RESOURCE_ALLOCATION_INFO*>(&h); };
        const std::uint64_t ambiguous_before = rt::d3d12_xs::struct_return_ambiguous_calls();
        const std::uint64_t unresolved_before = rt::d3d12_xs::struct_return_unresolved_calls();

        // A stale vtable pointer in the buffer, with a `real` word that faults when followed (0x10): the probe
        // rejects the buffer under SEH and the real proxy is found in either order.
        Holder stale{{proxy_vtable, 0x10, 0, 0}};
        auto* ret = xbox_fn(&stale, dev_proxy, 0x1, 2, &res_desc);
        check(ret == as_info(stale) && as_info(stale)->SizeInBytes == 0x110102ull && mock_dev->last_descs == &res_desc,
              "Xbox order: a buffer starting with the proxy vtable (faulting real) is told apart from the proxy");
        stale = Holder{{proxy_vtable, 0x10, 0, 0}};
        ret = msvc_fn(dev_proxy, &stale, 0x1, 3, &res_desc);
        check(ret == as_info(stale) && as_info(stale)->SizeInBytes == 0x110103ull,
              "MSVC order: a buffer starting with the proxy vtable (faulting real) is told apart from the proxy");
        stale = Holder{{proxy_vtable, 0, 0, 0}};
        ret = xbox_fn(&stale, dev_proxy, 0x2, 1, &res_desc);
        check(ret == as_info(stale) && as_info(stale)->SizeInBytes == 0x110201ull,
              "Xbox order: a buffer starting with the proxy vtable (null real) is told apart from the proxy");
        check(rt::d3d12_xs::struct_return_ambiguous_calls() == ambiguous_before,
              "a stale vtable the probe tells apart is not counted as ambiguous");

        // A forged buffer that looks like a whole live proxy (real = the mock, real_vtable = the mock's vtable):
        // the probe cannot tell them apart, RCX is kept (right for the MSVC order), and the case is counted.
        Holder forged{{proxy_vtable, reinterpret_cast<std::uint64_t>(mock_dev),
                       reinterpret_cast<std::uint64_t>(*reinterpret_cast<void**>(mock_dev)), 0}};
        ret = msvc_fn(dev_proxy, &forged, 0x3, 1, &res_desc);
        check(ret == as_info(forged) && as_info(forged)->SizeInBytes == 0x110301ull &&
                  rt::d3d12_xs::struct_return_ambiguous_calls() == ambiguous_before + 1,
              "MSVC order: a buffer forged as a live proxy is ambiguous, RCX is kept and the call is counted");

        // Neither register is the proxy: nothing reaches the device, nothing is written, RAX is 0.
        struct {
            void* vtable;
        } not_a_proxy{&not_a_proxy};
        Holder untouched{{0x1111, 0x2222, 0, 0}};
        const int calls_before = mock_dev->slot25_calls;
        ret = msvc_fn(&not_a_proxy, &untouched, 0, 1, &res_desc);
        check(ret == nullptr && untouched.words[0] == 0x1111 && untouched.words[1] == 0x2222 &&
                  mock_dev->slot25_calls == calls_before,
              "neither RCX nor RDX is the proxy: RAX = 0, buffer untouched, device not called");
        // A garbage pointer that faults on read: classified under SEH, not dereferenced into a crash.
        ret = xbox_fn(&untouched, reinterpret_cast<void*>(0x10), 0, 1, &res_desc);
        check(ret == nullptr && untouched.words[0] == 0x1111 && mock_dev->slot25_calls == calls_before,
              "a faulting pointer in place of the proxy: RAX = 0, no crash, device not called");
        check(rt::d3d12_xs::struct_return_unresolved_calls() == unresolved_before + 2,
              "both calls without a proxy are counted as unresolved");
    }

    dev_proxy->Release();
    std::printf("\n%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
