// Console device slot 86 streams: the console subobject enum numbers the mesh shader 24 and the amplification
// shader 25, the reverse of the PC enum (AS 24, MS 25). The Vulkan layer parses slot 86 streams with that enum
// (rt::d3d12::create_console_pipeline_state_handler, registered on the device) and forwards other streams to the
// PC CreatePipelineState. This exercises the handler's argument checks and the subobject swap on a real device.
// No shaders or game data: with an empty stage the parse succeeds and creation then refuses it with E_INVALIDARG
// (the same result either way, so the swap itself is proven by the non-empty stage checks below, whose validation
// log names the stage). Set RECITY_VK_VALIDATION=1 for validation.
#include "vk_test_device.h"
#include "../shims/d3d12_com.h"
#include "../shims/d3d12_xs_device.h"

#include <fcntl.h>
#include <io.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

// The console handler is declared at the top of d3d12_vulkan_device.cpp, outside the public header.
namespace rt::d3d12 {
HRESULT create_console_pipeline_state_handler(ID3D12Device* device, const D3D12_PIPELINE_STATE_STREAM_DESC* desc,
                                              const IID* riid, void** out);
}

namespace {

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

// One subobject: 4-byte type, 4-byte padding, then a D3D12_SHADER_BYTECODE payload, 8-byte aligned.
struct alignas(8) ShaderSubobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
    std::uint32_t padding = 0;
    D3D12_SHADER_BYTECODE code{};
};

}  // namespace

int main() {
    vktest::Device vk;
    const auto status = vk.initialize();
    if (status == vktest::DeviceStatus::unavailable) return 77;
    EXPECT(status == vktest::DeviceStatus::ready);

    Ref<ID3D12Device> device;
    rt::d3d12::VulkanDeviceInfo info{};
    info.get_instance_proc = vk.instance_proc;
    info.instance = vk.instance;
    info.physical = vk.physical;
    info.device = vk.device;
    info.queue = vk.queue;
    info.queue_family = vk.family;
    EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(device.put()))) && device.get());
    EXPECT(rt::d3d12_xs::device_slot_overridden(86));

    const GUID pipeline_iid = __uuidof(ID3D12PipelineState);
    void* out = reinterpret_cast<void*>(0xdead);
    const D3D12_PIPELINE_STATE_STREAM_DESC null_stream_desc{sizeof(ShaderSubobject), nullptr};

    // Handler argument checks: no IID is E_POINTER, no device is E_NOINTERFACE, no stream is E_INVALIDARG.
    EXPECT(rt::d3d12::create_console_pipeline_state_handler(device.get(), &null_stream_desc, nullptr, &out) ==
           E_POINTER);
    EXPECT(rt::d3d12::create_console_pipeline_state_handler(nullptr, &null_stream_desc, &pipeline_iid, &out) ==
           E_NOINTERFACE);
    EXPECT(rt::d3d12::create_console_pipeline_state_handler(device.get(), nullptr, &pipeline_iid, &out) ==
           E_INVALIDARG);
    EXPECT(out == nullptr);

    // Console streams with an empty stage bytecode parse (the console numbering is swapped for the PC enum) and
    // then fail validation: E_INVALIDARG, not a parse error and not E_NOTIMPL.
    for (const std::uint32_t console_type : {24u, 25u}) {
        ShaderSubobject subobject{static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(console_type)};
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(subobject), &subobject};
        out = reinterpret_cast<void*>(0xdead);
        const HRESULT hr = rt::d3d12::create_console_pipeline_state_handler(device.get(), &desc, &pipeline_iid, &out);
        EXPECT(hr == E_INVALIDARG && out == nullptr);
    }

    // With a non-empty stage, the swap decides which stage validation sees: console 24 is the mesh shader (refused
    // because this device did not enable VK_EXT_mesh_shader), console 25 is the amplification shader (refused as
    // unsupported). The device's first log line for each case names the stage, so the two are distinguishable.
    static const std::uint8_t shader_bytes[32] = {1, 2, 3, 4};
    const auto log_path = std::filesystem::temp_directory_path() / "recity_console_pso_stream_test.log";
    auto call_logging = [&](std::uint32_t console_type, std::string& log) {
        ShaderSubobject subobject{static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(console_type)};
        subobject.code.pShaderBytecode = shader_bytes;
        subobject.code.BytecodeLength = sizeof(shader_bytes);
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(subobject), &subobject};
        std::fflush(stderr);
        const int saved = _dup(_fileno(stderr));
        const int log_fd = _open(log_path.string().c_str(), _O_CREAT | _O_TRUNC | _O_RDWR, _S_IREAD | _S_IWRITE);
        _dup2(log_fd, _fileno(stderr));
        _close(log_fd);
        out = reinterpret_cast<void*>(0xdead);
        const HRESULT hr = rt::d3d12::create_console_pipeline_state_handler(device.get(), &desc, &pipeline_iid, &out);
        std::fflush(stderr);
        _dup2(saved, _fileno(stderr));
        _close(saved);
        std::ifstream in(log_path, std::ios::binary);
        log.assign(std::istreambuf_iterator<char>(in), {});
        return hr;
    };
    std::string log;
    const HRESULT hr_ms = call_logging(24, log);
    EXPECT(hr_ms == E_NOTIMPL && out == nullptr && log.find("mesh-shader PSOs need VK_EXT_mesh_shader") != std::string::npos &&
           log.find("amplification shaders") == std::string::npos);
    const HRESULT hr_as = call_logging(25, log);
    EXPECT(hr_as == E_NOTIMPL && out == nullptr && log.find("amplification shaders are not supported") != std::string::npos);

    // The PC CreatePipelineState path (ID3D12Device2, PC slot 47) does not swap the console numbering: console
    // type 24 is a PC AS there, and a malformed stream fails in the parser rather than in creation.
    {
        using CreatePsoFn = HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, const IID*, void**);
        auto** device_vtable = *reinterpret_cast<void***>(device.get());
        auto slot47 = reinterpret_cast<CreatePsoFn>(device_vtable[47]);
        ShaderSubobject subobject{static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(24)};
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(subobject), &subobject};
        out = reinterpret_cast<void*>(0xdead);
        EXPECT(slot47(device.get(), &desc, &pipeline_iid, &out) == E_INVALIDARG && out == nullptr);
        const std::uint32_t incomplete_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS;  // no room for its payload
        const D3D12_PIPELINE_STATE_STREAM_DESC bad_desc{sizeof(incomplete_type),
                                                         const_cast<std::uint32_t*>(&incomplete_type)};
        out = reinterpret_cast<void*>(0xdead);
        const HRESULT bad =
            rt::d3d12::create_console_pipeline_state_handler(device.get(), &bad_desc, &pipeline_iid, &out);
        EXPECT(bad == E_INVALIDARG && out == nullptr);
    }

    // Through the Xbox device proxy slot 86 the registered handler is reached with the real device behind it:
    // the empty console stream fails validation after parsing, exactly as the direct handler call does.
    {
        device->AddRef();
        void* proxy_raw = nullptr;
        EXPECT(SUCCEEDED(rt::d3d12_xs::create_device_proxy(device.get(), __uuidof(ID3D12Device), &proxy_raw)) &&
               proxy_raw);
        Ref<ID3D12Device> proxy;
        proxy.p = static_cast<ID3D12Device*>(proxy_raw);
        using Slot86Fn = HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, const IID*, void**);
        auto** vtable = *reinterpret_cast<void***>(proxy.get());
        auto slot86 = reinterpret_cast<Slot86Fn>(vtable[86]);
        ShaderSubobject subobject{static_cast<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE>(24)};
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(subobject), &subobject};
        out = reinterpret_cast<void*>(0xdead);
        const HRESULT hr = slot86(proxy.get(), &desc, &pipeline_iid, &out);
        EXPECT(hr == E_INVALIDARG && out == nullptr);
        out = reinterpret_cast<void*>(0xdead);
        EXPECT(slot86(proxy.get(), nullptr, &pipeline_iid, &out) == E_POINTER && out == nullptr);
        EXPECT(slot86(proxy.get(), &desc, nullptr, &out) == E_POINTER && out == nullptr);
    }
    std::fprintf(stderr, "ok\n");
    return 0;
}
