// Console Xbox depth format family 118-120 (D16_UNORM_S8_UINT; 119/120 the depth and stencil plane views),
// depth-bounds stream subobjects accepted and ignored, and 3D unordered-access views. GPU test, no game data.
#include "vk_test_device.h"
#include "d3d12_test_shaders.h"
#include "shader_fixture_path.h"
#include "../shims/d3d12_com.h"

#include <fcntl.h>
#include <io.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#if !defined(RECITY_TEST_PS_SPV) || !defined(RECITY_TEST_VS_FULLSCREEN_SPV)
#error "Test shader SPIR-V paths must be defined"
#endif

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

namespace {

constexpr DXGI_FORMAT kD16S8 = static_cast<DXGI_FORMAT>(118);
constexpr DXGI_FORMAT kR16X8 = static_cast<DXGI_FORMAT>(119);
constexpr DXGI_FORMAT kX16G8 = static_cast<DXGI_FORMAT>(120);
constexpr DXGI_FORMAT kUnknownFamily = static_cast<DXGI_FORMAT>(121);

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

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename Inner>
struct alignas(void*) Subobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    Inner inner;
};
using RootSubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*>;
using VsSubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE>;
using PsSubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE>;
using TopologySubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE>;
using TargetsSubobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY>;
using DepthStencil1Subobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1, D3D12_DEPTH_STENCIL_DESC1>;
using DepthStencil2Subobject = Subobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2, D3D12_DEPTH_STENCIL_DESC2>;

struct Stream {
    std::vector<std::uint8_t> bytes;
    template <typename S>
    Stream& add(const S& subobject) {
        const std::size_t at = bytes.size();
        bytes.resize(at + sizeof(S));
        std::memcpy(bytes.data() + at, &subobject, sizeof(S));
        return *this;
    }
    D3D12_PIPELINE_STATE_STREAM_DESC desc() { return {bytes.size(), bytes.data()}; }
};

D3D12_RT_FORMAT_ARRAY one_target() {
    D3D12_RT_FORMAT_ARRAY formats{};
    formats.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    formats.NumRenderTargets = 1;
    return formats;
}

std::string capture_stderr(const std::function<void()>& fn) {
    const auto path = std::filesystem::temp_directory_path() / "recity_console_depth_uav_test.log";
    std::fflush(stderr);
    const int saved = _dup(_fileno(stderr));
    const int fd = _open(path.string().c_str(), _O_CREAT | _O_TRUNC | _O_RDWR, _S_IREAD | _S_IWRITE);
    _dup2(fd, _fileno(stderr));
    _close(fd);
    fn();
    std::fflush(stderr);
    _dup2(saved, _fileno(stderr));
    _close(saved);
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

D3D12_RESOURCE_DESC texture_desc(DXGI_FORMAT format, UINT64 width, UINT64 height, UINT16 depth, UINT16 mips,
                                 UINT16 samples, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = depth > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = depth;
    desc.MipLevels = mips;
    desc.Format = format;
    desc.SampleDesc.Count = samples;
    desc.Flags = flags;
    return desc;
}

D3D12_DEPTH_STENCIL_DESC1 depth_state(bool bounds) {
    D3D12_DEPTH_STENCIL_DESC1 d{};
    d.DepthEnable = FALSE;
    d.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
    d.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
    d.FrontFace = d.BackFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                D3D12_COMPARISON_FUNC_ALWAYS};
    d.DepthBoundsTestEnable = bounds ? TRUE : FALSE;
    return d;
}

}  // namespace

int main() {
    vktest::Device vk;
    vk.request_buffer_device_address = true;
    const auto status = vk.initialize();
    if (status == vktest::DeviceStatus::unavailable) return 77;
    EXPECT(status == vktest::DeviceStatus::ready);
    if (!vk.buffer_device_address) {
        std::fprintf(stderr, "SKIP: no bufferDeviceAddress\n");
        return 77;
    }

    // Shader library for a VS + PS stream PSO (fixtures; no game data).
    const auto vs_prog = d3d12test::fssm_program({0x56531002, 0xbf810000});
    const auto ps_prog = d3d12test::fssm_program({0x50531001, 0xbf810000});
    const auto vs_container = d3d12test::shader_container(vs_prog);
    const auto ps_container = d3d12test::shader_container(ps_prog);
    const auto library = std::filesystem::temp_directory_path() / "recity_console_depth_uav_test";
    std::filesystem::create_directories(library);
    std::filesystem::copy_file(vktest::shader_fixture_path(RECITY_TEST_VS_FULLSCREEN_SPV),
                               library / "vs_fullscreen.spv", std::filesystem::copy_options::overwrite_existing);
    std::filesystem::copy_file(vktest::shader_fixture_path(RECITY_TEST_PS_SPV), library / "ps_draw.spv",
                               std::filesystem::copy_options::overwrite_existing);
    {
        std::ofstream index(library / "index.json", std::ios::binary);
        index << "{\"vs_fullscreen\": {\"stage\": \"vs\", \"fssm_sha256\": \"" << recity::sha256_hex(vs_prog)
              << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"input_signature\": []},\n"
                 " \"ps_draw\": {\"stage\": \"ps\", \"fssm_sha256\": \"" << recity::sha256_hex(ps_prog)
              << "\", \"bindings\": [], \"push_constant_bytes\": 144, \"outputs\": [0]}}";
    }

    rt::d3d12::VulkanDeviceInfo info{};
    info.get_instance_proc = vk.instance_proc;
    info.instance = vk.instance;
    info.physical = vk.physical;
    info.device = vk.device;
    info.queue = vk.queue;
    info.queue_family = vk.family;
    info.buffer_device_address = vk.buffer_device_address;
    info.shader_dir = library.string();
    info.subgroup = vk.subgroup;
    Ref<ID3D12Device> device;
    EXPECT(SUCCEEDED(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(device.put()))) && device.get());

    // Format support for the family: 118 is a depth-stencil format, 119/120 are its sampled plane views; the next
    // value is still unknown (E_FAIL), and multisample quality sizes are answered for the three.
    for (const DXGI_FORMAT format : {kD16S8, kR16X8, kX16G8}) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
        fs.Format = format;
        EXPECT(SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))));
        EXPECT(fs.Support1 != 0);
        if (format == kD16S8) {
            EXPECT((fs.Support1 & (D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL | D3D12_FORMAT_SUPPORT1_TEXTURE2D)) != 0);
        } else {
            EXPECT((fs.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) != 0);
        }
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{};
        levels.Format = format;
        levels.SampleCount = 1;
        EXPECT(SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels))));
        D3D12_FEATURE_DATA_FORMAT_INFO format_info{};
        format_info.Format = format;
        EXPECT(SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &format_info, sizeof(format_info))));
        EXPECT(format_info.PlaneCount == 2);  // depth and stencil planes, like the other depth-stencil families
    }
    {
        // A sampler-feedback format in the 189..191 block is a known format for multisample level counts.
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{};
        levels.Format = static_cast<DXGI_FORMAT>(190);
        levels.SampleCount = 1;
        EXPECT(SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels))));
    }
    {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
        fs.Format = kUnknownFamily;
        EXPECT(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)) == E_FAIL);
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels{};
        levels.Format = kUnknownFamily;
        levels.SampleCount = 1;
        EXPECT(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof(levels)) == E_FAIL);
        D3D12_FEATURE_DATA_FORMAT_INFO format_info{};
        format_info.Format = kUnknownFamily;
        EXPECT(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_INFO, &format_info, sizeof(format_info)) == E_INVALIDARG);
    }

    const D3D12_HEAP_PROPERTIES default_heap{D3D12_HEAP_TYPE_DEFAULT};
    // A 118 depth-stencil texture, its DSV, and the depth-plane (119) and stencil-plane (120) SRVs on it.
    const auto depth_desc = texture_desc(kD16S8, 32, 32, 1, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    Ref<ID3D12Resource> depth;
    EXPECT(SUCCEEDED(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &depth_desc,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&depth.p))));
    // The format family is depth-stencil, so a render-target flag is refused like the other depth families.
    {
        const auto bad_desc = texture_desc(kD16S8, 32, 32, 1, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        Ref<ID3D12Resource> refused;
        EXPECT(FAILED(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &bad_desc,
                                                      D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&refused.p))));
    }
    D3D12_DESCRIPTOR_HEAP_DESC view_heap_desc{};
    view_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_heap_desc.NumDescriptors = 8;
    Ref<ID3D12DescriptorHeap> view_heap;
    EXPECT(SUCCEEDED(device->CreateDescriptorHeap(&view_heap_desc, IID_PPV_ARGS(&view_heap.p))));
    const D3D12_CPU_DESCRIPTOR_HANDLE view_base = view_heap->GetCPUDescriptorHandleForHeapStart();
    const UINT increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto view_at = [&](UINT index) {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = view_base;
        handle.ptr += index * increment;
        return handle;
    };
    {
        D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc{};
        dsv_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
        dsv_heap_desc.NumDescriptors = 2;
        Ref<ID3D12DescriptorHeap> dsv_heap;
        EXPECT(SUCCEEDED(device->CreateDescriptorHeap(&dsv_heap_desc, IID_PPV_ARGS(&dsv_heap.p))));
        const D3D12_CPU_DESCRIPTOR_HANDLE dsv0 = dsv_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE dsv1 = dsv0;
        dsv1.ptr += device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
        device->CreateDepthStencilView(depth.get(), nullptr, dsv0);
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv_desc{};
        dsv_desc.Format = kD16S8;
        dsv_desc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(depth.get(), &dsv_desc, dsv1);

        // The plane views 119 (depth) and 120 (stencil) and the unspecified-format SRV: the format checks accept
        // the family for views on a 118 texture.
        std::string log = capture_stderr([&] {
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Texture2D = {0, 1, 0, 0};  // plane slice 0: the depth plane
            srv.Format = kR16X8;
            device->CreateShaderResourceView(depth.get(), &srv, view_at(0));
            srv.Texture2D.PlaneSlice = 1;  // the stencil plane
            srv.Format = kX16G8;
            device->CreateShaderResourceView(depth.get(), &srv, view_at(1));
            srv.Texture2D.PlaneSlice = 0;
            srv.Format = DXGI_FORMAT_UNKNOWN;
            device->CreateShaderResourceView(depth.get(), &srv, view_at(2));
        });
        if (log.find("stencil") != std::string::npos || log.find("view format") != std::string::npos) {
            std::fprintf(stderr, "plane SRV on the 118 texture was refused:\n%s\n", log.c_str());
            return 1;
        }
    }

    // ResolveSubresourceRegion names the 119 (depth plane) and 120 (stencil plane) formats: the resolve validation
    // maps them into the 118 family. Recording only; the list is discarded.
    {
        const auto src_desc = texture_desc(kD16S8, 32, 32, 1, 1, 4, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        const auto dst_desc = texture_desc(kD16S8, 32, 32, 1, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        Ref<ID3D12Resource> src, dst;
        EXPECT(SUCCEEDED(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &src_desc,
                                                         D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&src.p))));
        EXPECT(SUCCEEDED(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &dst_desc,
                                                         D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&dst.p))));
        Ref<ID3D12CommandAllocator> allocator;
        Ref<ID3D12GraphicsCommandList> list;
        EXPECT(SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator.p))));
        EXPECT(SUCCEEDED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr,
                                                   IID_PPV_ARGS(&list.p))));
        Ref<ID3D12GraphicsCommandList1> list1;
        EXPECT(SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&list1.p))));
        list1->ResolveSubresourceRegion(dst.get(), 0, 0, 0, src.get(), 0, nullptr, kR16X8, D3D12_RESOLVE_MODE_MIN);
        list1->ResolveSubresourceRegion(dst.get(), 1, 0, 0, src.get(), 1, nullptr, kX16G8, D3D12_RESOLVE_MODE_MIN);
        (void)list->Close();
    }

    // 3D unordered-access views: a whole-volume view is taken as is; a slice range is accepted with a one-time note.
    {
        const auto volume_desc = texture_desc(DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 4, 1, 1,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        Ref<ID3D12Resource> volume;
        EXPECT(SUCCEEDED(device->CreateCommittedResource(&default_heap, D3D12_HEAP_FLAG_NONE, &volume_desc,
                                                         D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                         IID_PPV_ARGS(&volume.p))));
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        uav.Texture3D = {0, 0, 4};
        std::string log = capture_stderr([&] {
            device->CreateUnorderedAccessView(volume.get(), nullptr, &uav, view_at(3));
        });
        if (log.find("3D unordered-access view") != std::string::npos) {
            std::fprintf(stderr, "whole-volume 3D UAV was refused:\n%s\n", log.c_str());
            return 1;
        }
        uav.Texture3D = {0, 1, 2};
        log = capture_stderr([&] {
            device->CreateUnorderedAccessView(volume.get(), nullptr, &uav, view_at(4));
        });
        EXPECT(log.find("3D unordered-access view with a W slice range") != std::string::npos);
    }

    // Depth bounds: stream subobject DEPTH_STENCIL1 (and DEPTH_STENCIL2) with DepthBoundsTestEnable is accepted and
    // ignored: the pipeline builds instead of E_NOTIMPL.
    {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs_desc{};
        rs_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        rs_desc.Desc_1_0 = {0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        const auto blob = d3d12test::serialize_root_signature(rs_desc);
        EXPECT(!blob.empty());
        Ref<ID3D12RootSignature> root;
        EXPECT(SUCCEEDED(device->CreateRootSignature(0, blob.data(), blob.size(), IID_PPV_ARGS(&root.p))));
        Ref<ID3D12Device2> device2;
        EXPECT(SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device2.p))));
        const D3D12_SHADER_BYTECODE vs{vs_container.data(), vs_container.size()};
        const D3D12_SHADER_BYTECODE ps{ps_container.data(), ps_container.size()};
        const auto base = [&](Stream& s) {
            s.add(RootSubobject{.inner = root.get()}).add(VsSubobject{.inner = vs}).add(PsSubobject{.inner = ps});
            s.add(TopologySubobject{.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE}).add(TargetsSubobject{.inner = one_target()});
        };
        Stream bounds1;
        base(bounds1);
        bounds1.add(DepthStencil1Subobject{.inner = depth_state(true)});
        D3D12_PIPELINE_STATE_STREAM_DESC desc = bounds1.desc();
        Ref<ID3D12PipelineState> pso1;
        const HRESULT hr1 = device2->CreatePipelineState(&desc, IID_PPV_ARGS(&pso1.p));
        if (FAILED(hr1))
            std::fprintf(stderr, "depth bounds (DEPTH_STENCIL1) PSO failed: 0x%08lx\n", static_cast<unsigned long>(hr1));
        EXPECT(SUCCEEDED(hr1) && pso1.get());

        D3D12_DEPTH_STENCIL_DESC2 ds2{};
        ds2.DepthEnable = FALSE;
        ds2.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        ds2.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        ds2.StencilEnable = FALSE;
        ds2.FrontFace.StencilReadMask = ds2.BackFace.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        ds2.FrontFace.StencilWriteMask = ds2.BackFace.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        ds2.FrontFace.StencilFailOp = ds2.FrontFace.StencilDepthFailOp = ds2.FrontFace.StencilPassOp =
            D3D12_STENCIL_OP_KEEP;
        ds2.FrontFace.StencilFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        ds2.BackFace = ds2.FrontFace;
        ds2.DepthBoundsTestEnable = TRUE;
        Stream bounds2;
        base(bounds2);
        bounds2.add(DepthStencil2Subobject{.inner = ds2});
        D3D12_PIPELINE_STATE_STREAM_DESC desc2 = bounds2.desc();
        Ref<ID3D12PipelineState> pso2;
        const HRESULT hr2 = device2->CreatePipelineState(&desc2, IID_PPV_ARGS(&pso2.p));
        if (FAILED(hr2))
            std::fprintf(stderr, "depth bounds (DEPTH_STENCIL2) PSO failed: 0x%08lx\n", static_cast<unsigned long>(hr2));
        EXPECT(SUCCEEDED(hr2) && pso2.get());
    }

    std::fprintf(stderr, "ok\n");
    return 0;
}
