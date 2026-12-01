#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string_view>

#ifndef TINY_GPU_NATIVE
extern "C" __declspec(dllimport) HRESULT WINAPI D3D12XboxCreateDevice(IUnknown*, const void*, const IID*, void**);
#endif

namespace {
using Microsoft::WRL::ComPtr;
constexpr UINT side = 64;

bool check(HRESULT hr, const char* operation) {
    if (SUCCEEDED(hr)) return true;
    std::fprintf(stderr, "%s failed (0x%08lx)\n", operation, static_cast<unsigned long>(hr));
    return false;
}

#define REQUIRE(operation) if (!check((operation), #operation)) return false

struct Event {
    HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ~Event() { if (handle) CloseHandle(handle); }
};

class GateRelease {
    ID3D12Fence* gate_;
    Event requested_;
    HANDLE worker_ = nullptr;
    bool on_request_ = false;
    HRESULT signaled_ = E_FAIL;

    static DWORD WINAPI run(void* context) {
        auto* self = static_cast<GateRelease*>(context);
        self->on_request_ = WaitForSingleObject(self->requested_.handle, 5000) == WAIT_OBJECT_0;
        self->signaled_ = self->gate_->Signal(1);
        return 0;
    }

public:
    explicit GateRelease(ID3D12Fence* gate) : gate_(gate) {}
    ~GateRelease() { if (worker_) release(); }
    bool start() {
        if (requested_.handle) worker_ = CreateThread(nullptr, 0, run, this, 0, nullptr);
        return worker_ != nullptr;
    }
    bool release() {
        SetEvent(requested_.handle);
        WaitForSingleObject(worker_, INFINITE);
        CloseHandle(worker_);
        worker_ = nullptr;
        if (!on_request_) std::fputs("watchdog opened the gate before both submissions returned\n", stderr);
        return check(signaled_, "CPU fence Signal") && on_request_;
    }
};

bool wait_for_fence(ID3D12Fence* fence, UINT64 value, const Event& event) {
    if (!event.handle) return false;
    REQUIRE(fence->SetEventOnCompletion(value, event.handle));
    if (WaitForSingleObject(event.handle, 15000) == WAIT_OBJECT_0) return true;
    std::fprintf(stderr, "timed out waiting for fence %llu\n", value);
    return false;
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
    list->ResourceBarrier(1, &barrier);
}

struct Commands {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;

    bool init(ID3D12Device* device) {
        REQUIRE(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        REQUIRE(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                          IID_PPV_ARGS(&list)));
        return true;
    }

    void submit(ID3D12CommandQueue* queue) const {
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
    }
};

struct Targets {
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_CPU_DESCRIPTOR_HANDLE start{};
    UINT increment = 0;

    bool init(ID3D12Device* device) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{};
        desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        desc.NumDescriptors = 2;
        REQUIRE(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)));
        increment = device->GetDescriptorHandleIncrementSize(desc.Type);
#ifdef TINY_GPU_NATIVE
        start = heap->GetCPUDescriptorHandleForHeapStart();
#else
        // The Xbox method returns the handle in RAX. The Windows SDK member uses a hidden output pointer.
        const auto* vtable = *reinterpret_cast<void***>(heap.Get());
        using XboxGetCPUHandle = UINT64(WINAPI*)(ID3D12DescriptorHeap*);
        start.ptr = reinterpret_cast<XboxGetCPUHandle>(vtable[9])(heap.Get());
#endif
        return increment && start.ptr;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE slot(UINT index) const {
        return {start.ptr + SIZE_T(index) * increment};
    }
};

struct GateFrame {
    Commands commands;
    ComPtr<ID3D12Resource> target;
    ComPtr<ID3D12Resource> readback;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};

    bool record(ID3D12Device* device, D3D12_CPU_DESCRIPTOR_HANDLE rtv, const float* color) {
        D3D12_RESOURCE_DESC texture{};
        texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texture.Width = texture.Height = side;
        texture.DepthOrArraySize = texture.MipLevels = texture.SampleDesc.Count = 1;
        texture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        REQUIRE(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
                                                D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));
        UINT64 bytes = 0;
        device->GetCopyableFootprints(&texture, 0, 1, 0, &footprint, nullptr, nullptr, &bytes);
        if (bytes < side * side * 4 || footprint.Footprint.RowPitch < side * 4) return false;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = bytes;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        REQUIRE(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));
        if (!commands.init(device)) return false;
        device->CreateRenderTargetView(target.Get(), nullptr, rtv);
        auto* list = commands.list.Get();
        list->ClearRenderTargetView(rtv, color, 0, nullptr);
        transition(list, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = target.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        REQUIRE(list->Close());
        return true;
    }

    bool write(std::ofstream& output) const {
        void* mapped = nullptr;
        REQUIRE(readback->Map(0, nullptr, &mapped));
        if (!mapped) return false;
        const auto* row = static_cast<const char*>(mapped) + footprint.Offset;
        for (UINT y = 0; y < side; ++y) {
            output.write(row, side * 4);
            row += footprint.Footprint.RowPitch;
        }
        const D3D12_RANGE no_writes{};
        readback->Unmap(0, &no_writes);
        return output.good();
    }
};

bool run_gate(ID3D12Device* device, const std::filesystem::path& result) {
    constexpr float colors[2][4]{{1, 0, 0, 1}, {0, 1, 1, 1}};
    Targets targets;
    std::array<GateFrame, 2> frames;
    if (!targets.init(device)) return false;
    for (UINT i = 0; i < frames.size(); ++i)
        if (!frames[i].record(device, targets.slot(i), colors[i])) return false;

    ComPtr<ID3D12Fence> gate, done;
    ComPtr<ID3D12CommandQueue> queue;
    Event finished;
    D3D12_COMMAND_QUEUE_DESC desc{};
    REQUIRE(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)));
    REQUIRE(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done)));
    REQUIRE(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
    GateRelease release(gate.Get());
    if (!finished.handle || !release.start()) return false;

    bool queued = check(queue->Wait(gate.Get(), 1), "Queue Wait");
    for (UINT i = 0; queued && i < frames.size(); ++i) {
        frames[i].commands.submit(queue.Get());
        queued = check(queue->Signal(done.Get(), i + 1), "Queue Signal");
    }
    const UINT64 before = done->GetCompletedValue();
    const bool opened = release.release();
    if (!queued && FAILED(queue->Signal(done.Get(), 2))) return false;
    if (!wait_for_fence(done.Get(), 2, finished)) return false;
    const UINT64 after = done->GetCompletedValue();
    std::printf("flight gate: completed before CPU release=%llu, after final wait=%llu\n", before, after);
    if (!queued || !opened || before != 0 || after != 2) return false;
    REQUIRE(device->GetDeviceRemovedReason());

    const LUID luid = device->GetAdapterLuid();
    std::ofstream out(result, std::ios::binary);
    out.write(reinterpret_cast<const char*>(&luid), sizeof(luid));
    out.write(reinterpret_cast<const char*>(&before), sizeof(before));
    out.write(reinterpret_cast<const char*>(&after), sizeof(after));
    for (const auto& frame : frames)
        if (!frame.write(out)) return false;
    out.close();
    return out.good();
}

#ifndef TINY_GPU_NATIVE
bool run_present(ID3D12Device* device, UINT frame_count) {
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    constexpr int size = static_cast<int>(side);
    const int left = (GetSystemMetrics(SM_CXSCREEN) - size) / 2;
    const int top = (GetSystemMetrics(SM_CYSCREEN) - size) / 2;
    struct Window {
        HWND handle;
        ~Window() { if (handle) DestroyWindow(handle); }
    } window{CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, L"STATIC", L"ReCity guest frame gate",
                             WS_POPUP | WS_VISIBLE, left, top, size, size, nullptr, nullptr,
                             GetModuleHandleW(nullptr), nullptr)};
    if (!window.handle) return false;
    UpdateWindow(window.handle);

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = desc.Height = side;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    ComPtr<IDXGIFactory2> factory;
    ComPtr<ID3D12CommandQueue> queue, producer;
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    REQUIRE(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
    REQUIRE(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
    REQUIRE(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&producer)));
    ComPtr<IDXGISwapChain1> chain1;
    REQUIRE(factory->CreateSwapChainForHwnd(queue.Get(), window.handle, &desc, nullptr, nullptr, &chain1));
    ComPtr<IDXGISwapChain3> chain;
    REQUIRE(chain1.As(&chain));

    Targets targets;
    std::array<Commands, 2> commands;
    std::array<ComPtr<ID3D12Resource>, 2> buffers;
    std::array<UINT64, 2> submitted{};
    if (!targets.init(device)) return false;
    for (UINT i = 0; i < buffers.size(); ++i) {
        REQUIRE(chain->GetBuffer(i, IID_PPV_ARGS(&buffers[i])));
        device->CreateRenderTargetView(buffers[i].Get(), nullptr, targets.slot(i));
        if (!commands[i].init(device)) return false;
    }
    ComPtr<ID3D12Fence> fence, ready;
    REQUIRE(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    REQUIRE(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ready)));
    Event event;
    UINT reuse_waits = 0, final_waits = 0, reuses = 0, before_reuse = 0, peak = 0, pending = 0;
    const UINT first = chain->GetCurrentBackBufferIndex();
    const LUID luid = device->GetAdapterLuid();
    if (luid.HighPart == 0 && luid.LowPart == 0) return false;
    std::printf("present adapter LUID %08lx:%08lx\n", static_cast<unsigned long>(luid.HighPart), luid.LowPart);
    for (UINT frame = 0; frame < frame_count; ++frame) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        const UINT slot = chain->GetCurrentBackBufferIndex();
        if (slot != (first + frame) % desc.BufferCount) return false;
        auto& current = commands[slot];
        auto* list = current.list.Get();
        if (submitted[slot]) {
            if (!reuses) before_reuse = frame;
            ++reuses;
            --pending;
            if (fence->GetCompletedValue() < submitted[slot]) {
                ++reuse_waits;
                if (!wait_for_fence(fence.Get(), submitted[slot], event)) return false;
            }
            REQUIRE(current.allocator->Reset());
            REQUIRE(list->Reset(current.allocator.Get(), nullptr));
        }
        const float color[]{static_cast<float>(frame + 1) / 255.0f, frame % 2 ? 1.0f : 0.0f, 0, 1};
        auto* target = buffers[slot].Get();
        transition(list, target, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        list->ClearRenderTargetView(targets.slot(slot), color, 0, nullptr);
        transition(list, target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        REQUIRE(list->Close());
        current.submit(queue.Get());
        // Present must consume this GPU wait before it copies the back buffer to the swapchain.
        REQUIRE(producer->Signal(ready.Get(), frame + 1));
        REQUIRE(queue->Wait(ready.Get(), frame + 1));
        if (chain->Present(1, 0) != S_OK) {
            std::fprintf(stderr, "Present failed on frame %u\n", frame);
            return false;
        }
        submitted[slot] = frame + 1;
        REQUIRE(queue->Signal(fence.Get(), submitted[slot]));
        peak = (std::max)(peak, ++pending);
    }
    if (fence->GetCompletedValue() < frame_count) {
        ++final_waits;
        if (!wait_for_fence(fence.Get(), frame_count, event)) return false;
    }
    const UINT64 completed = fence->GetCompletedValue();
    std::printf("frame slots=2 submitted=%u before_first_reuse=%u slot_reuses=%u peak_unretired=%u drained=%u "
                "reuse_waits=%u final_waits=%u fence=%u completed=%llu\n",
                frame_count, before_reuse, reuses, peak, pending, reuse_waits, final_waits, frame_count, completed);
    REQUIRE(device->GetDeviceRemovedReason());
    return completed == frame_count;
}
#endif
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) return 1;
    const std::wstring_view mode(argv[1]);
    ComPtr<ID3D12Device> device;
#ifdef TINY_GPU_NATIVE
    if (mode != L"--gate" || argc != 4) return 1;
    std::ifstream guest(std::filesystem::path(argv[3]), std::ios::binary);
    LUID luid{};
    if (!guest.read(reinterpret_cast<char*>(&luid), sizeof(luid)) || (luid.HighPart == 0 && luid.LowPart == 0))
        return 1;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    if (!check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2") ||
        !check(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)), "EnumAdapterByLuid") ||
        !check(adapter->GetDesc1(&desc), "GetDesc1"))
        return 1;
    if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
        std::puts("native control requires a hardware adapter");
        return 77;
    }
    std::printf("native adapter: %ls (%04x:%04x)\n", desc.Description, desc.VendorId, desc.DeviceId);
    if (!check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice"))
        return 1;
#else
    const IID iid = __uuidof(ID3D12Device);
    const HRESULT created = D3D12XboxCreateDevice(nullptr, nullptr, &iid,
                                                  reinterpret_cast<void**>(device.GetAddressOf()));
    if (created == DXGI_ERROR_NOT_FOUND) return 77;
    if (!check(created, "D3D12XboxCreateDevice")) return 1;
    if (mode == L"--present" && argc == 4) {
        const std::wstring_view count(argv[2]);
        if (count.empty() || count.size() > 2 || count.find_first_not_of(L"0123456789") != count.npos) return 1;
        const auto frames = static_cast<UINT>(std::wcstoul(argv[2], nullptr, 10));
        return frames && frames <= 60 && run_present(device.Get(), frames) ? 0 : 1;
    }
    if (mode != L"--gate" || argc != 3) return 1;
#endif
    return run_gate(device.Get(), argv[2]) ? 0 : 1;
}
