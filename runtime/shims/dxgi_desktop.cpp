// Desktop DXGI presentation for guest PEs using the Vulkan D3D12 device.
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>

#include "d3d12_com.h"
#include "shims.h"

namespace {
using Microsoft::WRL::ComPtr;
using namespace rt::d3d12;

template<class Derived, class Interface>
class RefCounted : public Interface {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --refs_;
        if (!left) delete static_cast<Derived*>(this);
        return left;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IDXGIObject) && !Derived::supports(iid))
            return E_NOINTERFACE;
        *out = static_cast<Interface*>(this);
        AddRef();
        return S_OK;
    }
private:
    std::atomic<ULONG> refs_{1};
};

class SwapChain final : public RefCounted<SwapChain, IDXGISwapChain3> {
public:
    SwapChain(IDXGIFactory2* factory, ID3D12CommandQueue* queue, HWND window, DXGI_SWAP_CHAIN_DESC1 desc)
        : factory_(factory), queue_(queue), window_(window), desc_(desc) {}
    ~SwapChain() {
        if (presenter_) destroy_desktop_presenter(presenter_);
    }

    static bool supports(REFIID iid) {
        return iid == __uuidof(IDXGIDeviceSubObject) || iid == __uuidof(IDXGISwapChain) ||
               iid == __uuidof(IDXGISwapChain1) || iid == __uuidof(IDXGISwapChain2) ||
               iid == __uuidof(IDXGISwapChain3);
    }

    HRESULT initialize() {
        HRESULT hr = queue_->GetDevice(IID_PPV_ARGS(&device_));
        if (FAILED(hr)) return hr;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC image{};
        image.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        image.Width = desc_.Width;
        image.Height = desc_.Height;
        image.DepthOrArraySize = image.MipLevels = 1;
        image.SampleDesc = desc_.SampleDesc;
        image.Format = desc_.Format;
        image.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        for (auto& buffer : buffers_) {
            hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &image,
                D3D12_RESOURCE_STATE_PRESENT, nullptr, IID_PPV_ARGS(&buffer));
            if (FAILED(hr)) return hr;
        }
        return create_desktop_presenter(queue_.Get(), window_, desc_.Width, desc_.Height, &presenter_);
    }

    HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (index >= buffers_.size()) return DXGI_ERROR_INVALID_CALL;
        return buffers_[index]->QueryInterface(iid, out);
    }
    UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override { return count_ % static_cast<UINT>(buffers_.size()); }
    HRESULT STDMETHODCALLTYPE Present(UINT interval, UINT flags) override {
        // This is a windowed, mono FIFO chain without tearing or an output restriction.
        constexpr UINT possible_flags = DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE |
            DXGI_PRESENT_RESTART | DXGI_PRESENT_DO_NOT_WAIT | DXGI_PRESENT_USE_DURATION;
        if (interval > 4 || (flags & ~possible_flags)) return DXGI_ERROR_INVALID_CALL;
        if (interval != 1 || flags) return DXGI_ERROR_UNSUPPORTED;
        std::lock_guard lock(present_mutex_);
        const HRESULT hr = desktop_present(presenter_, buffers_[GetCurrentBackBufferIndex()].Get());
        if (hr == S_OK) ++count_;
        return hr;
    }
    HRESULT STDMETHODCALLTYPE Present1(UINT interval, UINT flags, const DXGI_PRESENT_PARAMETERS* params) override {
        if (!params) return DXGI_ERROR_INVALID_CALL;
        if (params->DirtyRectsCount || params->pScrollRect || params->pScrollOffset) return DXGI_ERROR_UNSUPPORTED;
        return Present(interval, flags);
    }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* count) override {
        if (!count) return E_POINTER;
        *count = count_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1* desc) override {
        if (!desc) return E_POINTER;
        *desc = desc_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* desc) override {
        if (!desc) return E_POINTER;
        *desc = {};
        desc->BufferDesc.Width = desc_.Width;
        desc->BufferDesc.Height = desc_.Height;
        desc->BufferDesc.Format = desc_.Format;
        desc->SampleDesc = desc_.SampleDesc;
        desc->BufferUsage = desc_.BufferUsage;
        desc->BufferCount = desc_.BufferCount;
        desc->OutputWindow = window_;
        desc->Windowed = TRUE;
        desc->SwapEffect = desc_.SwapEffect;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetHwnd(HWND* window) override {
        if (!window) return E_POINTER;
        *window = window_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID iid, void** out) override { return factory_->QueryInterface(iid, out); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** out) override { return device_->QueryInterface(iid, out); }
    HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC* desc) override {
        if (!desc) return E_POINTER;
        *desc = {};
        desc->Windowed = TRUE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* full, IDXGIOutput** target) override {
        if (full) *full = FALSE;
        if (target) *target = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL full, IDXGIOutput* target) override {
        return !full && !target ? S_OK : DXGI_ERROR_UNSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE GetSourceSize(UINT* width, UINT* height) override {
        if (!width || !height) return E_POINTER;
        *width = desc_.Width;
        *height = desc_.Height;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return DXGI_ERROR_INVALID_CALL;
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        RECT area{};
        POINT origin{};
        if (!GetClientRect(window_, &area) || !ClientToScreen(window_, &origin)) return DXGI_ERROR_INVALID_CALL;
        OffsetRect(&area, origin.x, origin.y);
        const HMONITOR monitor = MonitorFromRect(&area, MONITOR_DEFAULTTONEAREST);
        ComPtr<IDXGIFactory4> factory;
        HRESULT hr = factory_.As(&factory);
        if (FAILED(hr)) return hr;
        ComPtr<IDXGIAdapter> adapter;
        hr = factory->EnumAdapterByLuid(device_->GetAdapterLuid(), IID_PPV_ARGS(&adapter));
        if (FAILED(hr)) return hr;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(i, &output);
            if (FAILED(hr)) return hr;
            DXGI_OUTPUT_DESC desc{};
            hr = output->GetDesc(&desc);
            if (FAILED(hr)) return hr;
            if (desc.Monitor == monitor) {
                *out = output.Detach();
                return S_OK;
            }
        }
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID, UINT, const void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID, const IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID, UINT*, void*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS*) override { return E_NOTIMPL; }
    BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override { return FALSE; }
    HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetSourceSize(UINT, UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT*) override { return E_NOTIMPL; }
    HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override { return nullptr; }
    HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE, UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ResizeBuffers1(UINT, UINT, UINT, DXGI_FORMAT, UINT, const UINT*, IUnknown* const*) override {
        return E_NOTIMPL;
    }
private:
    ComPtr<IDXGIFactory2> factory_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12Device> device_;
    HWND window_;
    DXGI_SWAP_CHAIN_DESC1 desc_;
    std::array<ComPtr<ID3D12Resource>, 2> buffers_;
    DesktopPresenter* presenter_ = nullptr;
    std::mutex present_mutex_;
    std::atomic<UINT> count_{0};
};

// Keep host adapter/output enumeration and factory private data. Never hand a runtime queue to host DXGI.
class Factory final : public RefCounted<Factory, IDXGIFactory7> {
public:
    explicit Factory(IDXGIFactory2* host) : host_(host) {
        host_.As(&host3_);
        host_.As(&host4_);
        host_.As(&host5_);
        host_.As(&host6_);
        host_.As(&host7_);
    }
    static bool supports(REFIID iid) {
        return iid == __uuidof(IDXGIFactory) || iid == __uuidof(IDXGIFactory1) || iid == __uuidof(IDXGIFactory2) ||
               iid == __uuidof(IDXGIFactory3) || iid == __uuidof(IDXGIFactory4) || iid == __uuidof(IDXGIFactory5) ||
               iid == __uuidof(IDXGIFactory6) || iid == __uuidof(IDXGIFactory7);
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if ((iid == __uuidof(IDXGIFactory3) && !host3_) || (iid == __uuidof(IDXGIFactory4) && !host4_) ||
            (iid == __uuidof(IDXGIFactory5) && !host5_) || (iid == __uuidof(IDXGIFactory6) && !host6_) ||
            (iid == __uuidof(IDXGIFactory7) && !host7_)) {
            *out = nullptr;
            return E_NOINTERFACE;
        }
        return RefCounted::QueryInterface(iid, out);
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForHwnd(IUnknown* object, HWND window, const DXGI_SWAP_CHAIN_DESC1* input,
            const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fullscreen, IDXGIOutput* restrict_to, IDXGISwapChain1** out) override {
        if (!is_runtime_command_queue(object))
            return host_->CreateSwapChainForHwnd(object, window, input, fullscreen, restrict_to, out);
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!input || !object || !window) return DXGI_ERROR_INVALID_CALL;
        DXGI_SWAP_CHAIN_DESC1 desc = *input;
        if (restrict_to || (fullscreen && !fullscreen->Windowed) ||
            desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || desc.SampleDesc.Count != 1 || desc.SampleDesc.Quality ||
            desc.BufferCount != 2 || desc.BufferUsage != DXGI_USAGE_RENDER_TARGET_OUTPUT ||
            desc.SwapEffect != DXGI_SWAP_EFFECT_FLIP_DISCARD || desc.Scaling != DXGI_SCALING_STRETCH ||
            (desc.AlphaMode != DXGI_ALPHA_MODE_IGNORE && desc.AlphaMode != DXGI_ALPHA_MODE_UNSPECIFIED) ||
            desc.Stereo || desc.Flags) return DXGI_ERROR_UNSUPPORTED;
        RECT area{};
        if (!GetClientRect(window, &area)) return DXGI_ERROR_INVALID_CALL;
        const UINT width = static_cast<UINT>(area.right - area.left);
        const UINT height = static_cast<UINT>(area.bottom - area.top);
        if (!width || !height) return DXGI_ERROR_INVALID_CALL;
        if (!desc.Width) desc.Width = width;
        if (!desc.Height) desc.Height = height;
        if (desc.Width != width || desc.Height != height) return DXGI_ERROR_UNSUPPORTED;
        ComPtr<ID3D12CommandQueue> queue;
        HRESULT hr = object->QueryInterface(IID_PPV_ARGS(&queue));
        if (FAILED(hr) || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT) return DXGI_ERROR_INVALID_CALL;
        ComPtr<SwapChain> swap;
        swap.Attach(new (std::nothrow) SwapChain(this, queue.Get(), window, desc));
        if (!swap) return E_OUTOFMEMORY;
        hr = swap->initialize();
        if (FAILED(hr)) return hr;
        *out = swap.Detach();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID key, UINT size, const void* data) override {
        return host_->SetPrivateData(key, size, data);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID key, const IUnknown* value) override {
        return host_->SetPrivateDataInterface(key, value);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID key, UINT* size, void* data) override {
        return host_->GetPrivateData(key, size, data);
    }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID iid, void** out) override { return host_->GetParent(iid, out); }
    HRESULT STDMETHODCALLTYPE EnumAdapters(UINT i, IDXGIAdapter** out) override { return host_->EnumAdapters(i, out); }
    HRESULT STDMETHODCALLTYPE MakeWindowAssociation(HWND window, UINT flags) override {
        return host_->MakeWindowAssociation(window, flags);
    }
    HRESULT STDMETHODCALLTYPE GetWindowAssociation(HWND* window) override { return host_->GetWindowAssociation(window); }
    HRESULT STDMETHODCALLTYPE CreateSoftwareAdapter(HMODULE module, IDXGIAdapter** out) override {
        return host_->CreateSoftwareAdapter(module, out);
    }
    HRESULT STDMETHODCALLTYPE EnumAdapters1(UINT i, IDXGIAdapter1** out) override { return host_->EnumAdapters1(i, out); }
    BOOL STDMETHODCALLTYPE IsCurrent() override { return host_->IsCurrent(); }
    BOOL STDMETHODCALLTYPE IsWindowedStereoEnabled() override { return host_->IsWindowedStereoEnabled(); }
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return host3_->GetCreationFlags(); }
    HRESULT STDMETHODCALLTYPE EnumAdapterByLuid(LUID luid, REFIID iid, void** out) override {
        return host4_->EnumAdapterByLuid(luid, iid, out);
    }
    HRESULT STDMETHODCALLTYPE EnumWarpAdapter(REFIID iid, void** out) override { return host4_->EnumWarpAdapter(iid, out); }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(DXGI_FEATURE feature, void* data, UINT size) override {
        return host5_->CheckFeatureSupport(feature, data, size);
    }
    HRESULT STDMETHODCALLTYPE EnumAdapterByGpuPreference(UINT i, DXGI_GPU_PREFERENCE pref, REFIID iid, void** out) override {
        return host6_->EnumAdapterByGpuPreference(i, pref, iid, out);
    }
    HRESULT STDMETHODCALLTYPE RegisterAdaptersChangedEvent(HANDLE event, DWORD* cookie) override {
        return host7_->RegisterAdaptersChangedEvent(event, cookie);
    }
    HRESULT STDMETHODCALLTYPE UnregisterAdaptersChangedEvent(DWORD cookie) override {
        return host7_->UnregisterAdaptersChangedEvent(cookie);
    }
    HRESULT STDMETHODCALLTYPE GetSharedResourceAdapterLuid(HANDLE resource, LUID* luid) override {
        return host_->GetSharedResourceAdapterLuid(resource, luid);
    }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusWindow(HWND window, UINT msg, DWORD* cookie) override {
        return host_->RegisterStereoStatusWindow(window, msg, cookie);
    }
    HRESULT STDMETHODCALLTYPE RegisterStereoStatusEvent(HANDLE event, DWORD* cookie) override {
        return host_->RegisterStereoStatusEvent(event, cookie);
    }
    void STDMETHODCALLTYPE UnregisterStereoStatus(DWORD cookie) override { host_->UnregisterStereoStatus(cookie); }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusWindow(HWND window, UINT msg, DWORD* cookie) override {
        return host_->RegisterOcclusionStatusWindow(window, msg, cookie);
    }
    HRESULT STDMETHODCALLTYPE RegisterOcclusionStatusEvent(HANDLE event, DWORD* cookie) override {
        return host_->RegisterOcclusionStatusEvent(event, cookie);
    }
    void STDMETHODCALLTYPE UnregisterOcclusionStatus(DWORD cookie) override { host_->UnregisterOcclusionStatus(cookie); }
    HRESULT STDMETHODCALLTYPE CreateSwapChain(IUnknown* object, DXGI_SWAP_CHAIN_DESC* input,
                                              IDXGISwapChain** out) override {
        if (!is_runtime_command_queue(object)) return host_->CreateSwapChain(object, input, out);
        if (!out) return E_POINTER;
        *out = nullptr;
        if (!input) return DXGI_ERROR_INVALID_CALL;
        if (!input->Windowed || input->BufferDesc.Scaling == DXGI_MODE_SCALING_CENTERED) return DXGI_ERROR_UNSUPPORTED;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = input->BufferDesc.Width;
        desc.Height = input->BufferDesc.Height;
        desc.Format = input->BufferDesc.Format;
        desc.SampleDesc = input->SampleDesc;
        desc.BufferUsage = input->BufferUsage;
        desc.BufferCount = input->BufferCount;
        desc.SwapEffect = input->SwapEffect;
        desc.Flags = input->Flags;
        desc.Scaling = DXGI_SCALING_STRETCH;
        ComPtr<IDXGISwapChain1> swap;
        const HRESULT hr = CreateSwapChainForHwnd(object, input->OutputWindow, &desc, nullptr, nullptr, &swap);
        if (SUCCEEDED(hr)) *out = swap.Detach();
        return hr;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForCoreWindow(IUnknown* object, IUnknown* window,
            const DXGI_SWAP_CHAIN_DESC1* desc, IDXGIOutput* restrict_to, IDXGISwapChain1** out) override {
        if (!is_runtime_command_queue(object))
            return host_->CreateSwapChainForCoreWindow(object, window, desc, restrict_to, out);
        if (out) *out = nullptr;
        return DXGI_ERROR_UNSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE CreateSwapChainForComposition(IUnknown* object, const DXGI_SWAP_CHAIN_DESC1* desc,
                                                            IDXGIOutput* restrict_to, IDXGISwapChain1** out) override {
        if (!is_runtime_command_queue(object))
            return host_->CreateSwapChainForComposition(object, desc, restrict_to, out);
        if (out) *out = nullptr;
        return DXGI_ERROR_UNSUPPORTED;
    }
private:
    ComPtr<IDXGIFactory2> host_;
    ComPtr<IDXGIFactory3> host3_;
    ComPtr<IDXGIFactory4> host4_;
    ComPtr<IDXGIFactory5> host5_;
    ComPtr<IDXGIFactory6> host6_;
    ComPtr<IDXGIFactory7> host7_;
};

HRESULT WINAPI create_factory2(UINT flags, REFIID iid, void** out) {
    if (!out) return E_POINTER;
    *out = nullptr;
    static HMODULE dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    static auto host_create = dxgi ? reinterpret_cast<decltype(&::CreateDXGIFactory2)>(
                                         GetProcAddress(dxgi, "CreateDXGIFactory2")) : nullptr;
    if (!host_create) return DXGI_ERROR_UNSUPPORTED;
    char backend[16]{};
    size_t count = 0;
    if (getenv_s(&count, backend, "RECITY_D3D12") != 0 || std::strcmp(backend, "vulkan") != 0)
        return host_create(flags, iid, out);
    ComPtr<IDXGIFactory2> host;
    HRESULT hr = host_create(flags, IID_PPV_ARGS(&host));
    if (FAILED(hr)) return hr;
    ComPtr<Factory> factory;
    factory.Attach(new (std::nothrow) Factory(host.Get()));
    return factory ? factory->QueryInterface(iid, out) : E_OUTOFMEMORY;
}
}  // namespace

SHIM_TABLE(desktop_dxgi,
    {"dxgi.dll", "CreateDXGIFactory2", reinterpret_cast<void*>(&create_factory2)}
);
