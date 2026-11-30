// Draw and read back a translated synthetic triangle through the Xbox D3D12 device proxy.
// The same commands with equivalent HLSL run on the matching native D3D12 adapter.
#include "vk_test_device.h"
#include "d3d12_copy_compare.h"
#include "d3d12_gated_submits.h"
#include "d3d12_ordered_queue_handoff.h"
#include "d3d12_submit_trace.h"
#include "../shims/d3d12_com.h"
#include "../shims/d3d12_xs_device.h"

#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>

using Microsoft::WRL::ComPtr;

#define CHECK(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return false; } \
} while (0)

#define CHECK_HR(call) do { \
    const HRESULT check_result = (call); \
    if (FAILED(check_result)) { \
        std::fprintf(stderr, "line %d: %s returned 0x%08lX\n", __LINE__, #call, \
                     static_cast<unsigned long>(check_result)); \
        return false; \
    } \
} while (0)

namespace {
constexpr UINT width = 64, height = 64;
constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
using Color = std::array<std::uint8_t, 4>;
static_assert(sizeof(Color) == 4);
constexpr Color background{17, 34, 51, 68};
constexpr std::array<Color, 4> colors{{
    {219, 31, 137, 243},
    {41, 207, 53, 161},
    {73, 179, 199, 113},
    {73, 91, 239, 27},
}};
using Frames = std::array<std::vector<Color>, colors.size()>;
enum class DrawMode { VertexId, VertexBuffer, Indexed };
enum class RootLayout { Constants, Tables, ConstantsAndTables };

constexpr char hlsl[] = R"(
float4 vs_main(uint vertex : SV_VertexID) : SV_Position {
    return float4(vertex == 1 ? 0.5 : -0.5, vertex == 2 ? -0.5 : 0.5, 0, 1);
}
float4 vs_vertex_buffer(float2 position : POSITION0) : SV_Position {
    return float4(position, 0, 1);
}
cbuffer RootColor : register(b0) { float4 color; };
float4 ps_main() : SV_Target0 { return color; }
float4 ps_bgra() : SV_Target0 { return color.bgra; }
float4 ps_unindexed() : SV_Target0 { return color.grba; }
struct QuadVertex { float4 position : SV_Position; float2 uv : TEXCOORD0; };
QuadVertex vs_quad(float2 position : POSITION0) {
    QuadVertex v;
    v.position = float4(position, 0, 1);
    v.uv = position;
    return v;
}
QuadVertex vs_vertex_uv(float2 position : POSITION0, float2 uv : TEXCOORD0) {
    QuadVertex v;
    v.position = float4(position, 0, 1);
    v.uv = uv;
    return v;
}
QuadVertex vs_uv_first(float2 uv : TEXCOORD0, float2 position : POSITION0) {
    return vs_vertex_uv(position, uv);
}
Texture2D<float4> quadTexture : register(t0);
SamplerState quadSampler : register(s0);
float4 ps_quad(QuadVertex v) : SV_Target0 { return quadTexture.Sample(quadSampler, v.uv); }
)";

struct LookupShader {
    const wchar_t* filename;
    const char* entry;
    const char* profile;
};

constexpr LookupShader lookup_vertex_buffer{L"vs_vertex_buffer.dxbc", "vs_vertex_buffer", "vs_5_0"};
constexpr LookupShader lookup_rgba{L"ps_root_triangle.dxbc", "ps_main", "ps_5_0"};
constexpr LookupShader lookup_quad_vs{L"vs_textured_quad.dxbc", "vs_quad", "vs_5_0"};
constexpr LookupShader lookup_uv_vs{L"vs_vertex_uv.dxbc", "vs_vertex_uv", "vs_5_0"};
constexpr LookupShader lookup_uv_first{L"vs_uv_first.dxbc", "vs_uv_first", "vs_5_0"};
constexpr LookupShader lookup_quad_ps{L"ps_textured_quad.dxbc", "ps_quad", "ps_5_0"};
constexpr std::array lookup_shaders{
    LookupShader{L"vs_root_triangle.dxbc", "vs_main", "vs_5_0"},
    lookup_rgba,
    LookupShader{L"ps_lookup_bgra.dxbc", "ps_bgra", "ps_5_0"},
    LookupShader{L"triangle_ps_unknown.dxbc", "ps_unindexed", "ps_5_0"},
    lookup_vertex_buffer,
    lookup_quad_vs, lookup_uv_vs, lookup_uv_first, lookup_quad_ps,
};

struct VertexData {
    float prefix[4];
    float first[3][4];
    float second_view_guard[4][6];
    float second[4][6];
};

// Each position starts after a sentinel float. The second view has a larger stride and skips one vertex.
constexpr VertexData vertices{
    {4, 4, 4, 4},
    {{4, -0.5f,  0.5f, 4}, {4, 0.5f, 0.5f, 4}, {4, -0.5f, -0.5f, 4}},
    {}, // A stale upload-buffer binding with the second view offset fetches a degenerate triangle.
    {{4, 4, 4, 4, 4, 4}, {4, 0.625f, 0.125f, 4, 4, 4},
     {4, 0.625f, -0.625f, 4, 4, 4}, {4, -0.125f, -0.625f, 4, 4, 4}},
};
constexpr auto second_view_offset = offsetof(VertexData, second_view_guard);
constexpr auto second_upload_offset = offsetof(VertexData, second);

constexpr std::array<float, 4> guard_vertex{4, 4, 4, 4};
// The two triangles use sparse vertices. Consecutive vertex fetches cannot form either triangle.
constexpr std::array<std::array<float, 4>, 20> indexed_vertices{{
    guard_vertex, guard_vertex, guard_vertex, guard_vertex, guard_vertex,
    {4, -0.5f, 0.5f, 4}, guard_vertex, {4, 0.5f, 0.5f, 4}, guard_vertex, {4, -0.5f, -0.5f, 4},
    guard_vertex, {4, 0.625f, 0.125f, 4}, guard_vertex, guard_vertex, {4, 0.625f, -0.625f, 4},
    guard_vertex, {4, -0.125f, -0.625f, 4}, guard_vertex, guard_vertex, guard_vertex,
}};

// Each view skips a buffer prefix. The draw skips a further set of guard indices inside
// the view, and the trailing indices would draw the other triangle if the count were six.
constexpr std::array<std::uint16_t, 12> indices16{8, 8, 8, 8, 8, 8, 5, 3, 7, 9, 12, 14};
constexpr std::array<std::uint32_t, 15> indices32{11, 11, 11, 11, 11, 11, 11, 11, 11, 17, 19, 14, 8, 10, 12};
constexpr UINT index_view_offset16 = 4 * sizeof(indices16[0]);
constexpr UINT index_view_offset32 = 6 * sizeof(indices32[0]);

std::array<FLOAT, 4> unorm(Color color) {
    return {color[0] / 255.0f, color[1] / 255.0f, color[2] / 255.0f, color[3] / 255.0f};
}

std::array<UINT, 4> root_values(Color color) {
    const auto floats = unorm(color);
    std::array<UINT, 4> words;
    static_assert(sizeof(words) == sizeof(floats));
    std::memcpy(words.data(), floats.data(), sizeof(words));
    return words;
}

bool read_words(const wchar_t* path, std::vector<std::uint32_t>& words) {
    std::ifstream file(std::filesystem::path(path), std::ios::binary | std::ios::ate);
    const std::streamoff size = file.tellg();
    if (size <= 0 || size % sizeof(std::uint32_t) != 0) {
        std::fwprintf(stderr, L"Cannot read SPIR-V words from %ls\n", path);
        return false;
    }
    words.resize(static_cast<std::size_t>(size) / sizeof(std::uint32_t));
    file.seekg(0);
    CHECK(file.read(reinterpret_cast<char*>(words.data()), size));
    return true;
}

bool compile_hlsl(const char* entry, const char* profile, ComPtr<ID3DBlob>& shader) {
    ComPtr<ID3DBlob> errors;
    const HRESULT result = D3DCompile(hlsl, sizeof(hlsl) - 1, "d3d12_triangle.hlsl", nullptr, nullptr,
                                      entry, profile, D3DCOMPILE_ENABLE_STRICTNESS, 0, &shader, &errors);
    if (FAILED(result) && errors)
        std::fprintf(stderr, "D3DCompile %s: %s\n", entry, static_cast<const char*>(errors->GetBufferPointer()));
    CHECK_HR(result);
    return true;
}

bool emit_lookup_dxbc(const std::filesystem::path& directory) {
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    CHECK(!error);
    // Supply the same input inventory that shader_carve produces, including the untranslated PS.
    std::ofstream inventory(directory / "index.json");
    CHECK(inventory);
    inventory << "[\n";
    for (const auto& shader : lookup_shaders) {
        ComPtr<ID3DBlob> bytecode;
        CHECK(compile_hlsl(shader.entry, shader.profile, bytecode));
        const auto path = directory / shader.filename;
        CHECK_HR(D3DWriteBlobToFile(bytecode.Get(), path.c_str(), TRUE));
        if (&shader != &lookup_shaders.front()) inventory << ",\n";
        inventory << "{\"file\":\"" << path.filename().string() << "\",\"stage\":\""
                  << std::string(shader.profile, 2) << "\"}";
    }
    inventory << "\n]\n";
    inventory.close();
    CHECK(inventory);
    return true;
}

bool create_native_device(const VkPhysicalDeviceIDProperties& id, ComPtr<ID3D12Device>& device) {
    CHECK(id.deviceLUIDValid);
    LUID luid{};
    static_assert(sizeof(luid) == VK_LUID_SIZE);
    std::memcpy(&luid, id.deviceLUID, sizeof(luid));
    ComPtr<IDXGIFactory4> factory;
    CHECK_HR(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIAdapter1> adapter;
    CHECK_HR(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)));
    DXGI_ADAPTER_DESC1 desc{};
    CHECK_HR(adapter->GetDesc1(&desc));
    CHECK(!(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE));
    std::printf("Native D3D12 adapter matches Vulkan LUID %08lx:%08lx (vendor %04x, device %04x)\n",
                static_cast<unsigned long>(luid.HighPart), luid.LowPart, desc.VendorId, desc.DeviceId);
    CHECK_HR(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    return true;
}

bool create_proxy_device(const vktest::Device& vk, const VkPhysicalDeviceProperties& properties,
                         ComPtr<ID3D12Device>& device, PFN_vkGetInstanceProcAddr instance_proc = nullptr) {
    rt::d3d12::VulkanDeviceInfo info{};
    info.get_instance_proc = instance_proc ? instance_proc : vk.instance_proc;
    info.instance = vk.instance;
    info.physical = vk.physical;
    info.device = vk.device;
    info.queue = vk.queue;
    info.queue_family = vk.family;
    info.max_push_constants_size = properties.limits.maxPushConstantsSize;
    info.bindless = vk.bindless;
    info.bindless_partially_bound = vk.partially_bound;
    info.texture_compression_bc = vk.bc;
    info.robust_buffer_access2 = vk.robust_buffer_access2;
    info.graphics_descriptor_tables = vk.graphics_descriptor_tables;
    ComPtr<ID3D12Device> inner;
    CHECK_HR(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&inner)));
    CHECK_HR(rt::d3d12_xs::create_device_proxy(inner.Get(), IID_PPV_ARGS(&device)));
    rt::d3d12::set_device_outer(inner.Detach(), device.Get());
    return true;
}

bool create_draw_pipeline(ID3D12Device* device, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps,
                          bool use_vertex_buffer, ComPtr<ID3D12RootSignature>& root,
                          ComPtr<ID3D12PipelineState>& pso, HRESULT expected_result = S_OK,
                          RootLayout layout = RootLayout::Constants,
                          std::span<const D3D12_INPUT_ELEMENT_DESC> elements = {},
                          DXGI_FORMAT target_format = format) {
    std::array<D3D12_ROOT_PARAMETER, 3> parameters{};
    UINT count = 0;
    if (layout != RootLayout::Tables) {
        auto& constants = parameters[count++];
        constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        constants.Constants = {0, 0, 4};
        constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    const std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges{{
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, 1, 0, 0, 0},
    }};
    if (layout != RootLayout::Constants) {
        for (const auto& range : ranges) {
            auto& table = parameters[count++];
            table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            table.DescriptorTable = {1, &range};
            table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        }
    }
    const auto flags = use_vertex_buffer ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                                         : D3D12_ROOT_SIGNATURE_FLAG_NONE;
    const D3D12_ROOT_SIGNATURE_DESC root_desc{count, parameters.data(), 0, nullptr, flags};
    ComPtr<ID3DBlob> root_blob;
    CHECK_HR(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &root_blob, nullptr));
    CHECK_HR(device->CreateRootSignature(0, root_blob->GetBufferPointer(), root_blob->GetBufferSize(),
                                         IID_PPV_ARGS(&root)));

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root.Get();
    pso_desc.VS = vs;
    pso_desc.PS = ps;
    const D3D12_INPUT_ELEMENT_DESC position{
        "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, sizeof(float), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0,
    };
    if (!elements.empty()) pso_desc.InputLayout = {elements.data(), static_cast<UINT>(elements.size())};
    else if (use_vertex_buffer) pso_desc.InputLayout = {&position, 1};
    pso_desc.BlendState.RenderTarget[0] = {
        FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP,
        D3D12_COLOR_WRITE_ENABLE_ALL,
    };
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.RasterizerState.DepthClipEnable = TRUE;
    pso_desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pso_desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    pso_desc.DepthStencilState.FrontFace = {
        D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS,
    };
    pso_desc.DepthStencilState.BackFace = pso_desc.DepthStencilState.FrontFace;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = target_format;
    pso_desc.SampleDesc.Count = 1;
    const HRESULT result = device->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso));
    if (expected_result != S_OK) {
        std::printf("Unindexed pixel shader PSO returned 0x%08lX (%s output)\n",
                    static_cast<unsigned long>(result), pso ? "non-null" : "null");
        CHECK(result == expected_result && !pso);
        return true;
    }
    CHECK_HR(result);
    CHECK(pso);
    return true;
}

bool render(ID3D12Device* device, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps, bool xbox_abi,
            DrawMode mode, Frames& pixels, RootLayout layout = RootLayout::Constants) {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    CHECK(create_draw_pipeline(device, vs, ps, mode != DrawMode::VertexId, root, pso, S_OK, layout));

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC texture{};
    texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width = width;
    texture.Height = height;
    texture.DepthOrArraySize = texture.MipLevels = 1;
    texture.Format = format;
    texture.SampleDesc.Count = 1;
    texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> target;
    CHECK_HR(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
        D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target)));
    const D3D12_DESCRIPTOR_HEAP_DESC rtv_desc{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    CHECK_HR(device->CreateDescriptorHeap(&rtv_desc, IID_PPV_ARGS(&rtv_heap)));
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
    if (xbox_abi) {
        CHECK(rt::d3d12_xs::is_heap_proxy(rtv_heap.Get()));
        // Xbox heap slot 9 returns the handle in RAX. The native C++ ABI uses a hidden return pointer.
        using GetCpuHandle = SIZE_T(WINAPI*)(ID3D12DescriptorHeap*);
        const auto* vtable = *reinterpret_cast<void***>(rtv_heap.Get());
        rtv.ptr = reinterpret_cast<GetCpuHandle>(vtable[9])(rtv_heap.Get());
    } else {
        rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    }
    CHECK(rtv.ptr != 0);
    device->CreateRenderTargetView(target.Get(), nullptr, rtv);

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT64 total = 0;
    device->GetCopyableFootprints(&texture, 0, 1, 0, &footprint, nullptr, nullptr, &total);
    CHECK(total != UINT64_MAX && footprint.Footprint.Width == width && footprint.Footprint.Height == height);
    CHECK(footprint.Footprint.RowPitch >= width * sizeof(Color));
    CHECK(footprint.Offset + (height - 1) * UINT64(footprint.Footprint.RowPitch) + width * sizeof(Color) <= total);
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = total;
    buffer.Height = buffer.SampleDesc.Count = 1;
    buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    std::array<ComPtr<ID3D12Resource>, colors.size()> readbacks;
    for (auto& readback : readbacks)
        CHECK_HR(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&readback)));

    const auto make_upload = [&](const void* data, SIZE_T size, ComPtr<ID3D12Resource>& upload) {
        auto upload_desc = buffer;
        upload_desc.Width = size;
        auto upload_heap = heap;
        upload_heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        CHECK_HR(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &upload_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)));
        void* mapped = nullptr;
        const D3D12_RANGE no_reads{}, writes{0, size};
        CHECK_HR(upload->Map(0, &no_reads, &mapped));
        CHECK(mapped);
        std::memcpy(mapped, data, size);
        upload->Unmap(0, &writes);
        CHECK(upload->GetGPUVirtualAddress() != 0);
        return true;
    };
    ComPtr<ID3D12Resource> upload_vertices, default_vertices;
    std::array<D3D12_VERTEX_BUFFER_VIEW, 2> vertex_views{};
    std::array<ComPtr<ID3D12Resource>, 2> upload_indices;
    std::array<D3D12_INDEX_BUFFER_VIEW, 2> index_views{};
    if (mode == DrawMode::VertexBuffer) {
        CHECK(make_upload(&vertices, sizeof(vertices), upload_vertices));
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        buffer.Width = second_view_offset + sizeof(vertices.second);
        CHECK_HR(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&default_vertices)));
        const auto upload_address = upload_vertices->GetGPUVirtualAddress();
        const auto default_address = default_vertices->GetGPUVirtualAddress();
        CHECK(upload_address && default_address && upload_address != default_address);
        vertex_views = {{
            {upload_address + offsetof(VertexData, first), sizeof(vertices.first), sizeof(vertices.first[0])},
            {default_address + second_view_offset, sizeof(vertices.second), sizeof(vertices.second[0])},
        }};
    } else if (mode == DrawMode::Indexed) {
        CHECK(make_upload(indexed_vertices.data(), sizeof(indexed_vertices), upload_vertices));
        CHECK(make_upload(indices16.data(), sizeof(indices16), upload_indices[0]));
        CHECK(make_upload(indices32.data(), sizeof(indices32), upload_indices[1]));
        vertex_views[0] = {upload_vertices->GetGPUVirtualAddress(), sizeof(indexed_vertices), sizeof(indexed_vertices[0])};
        index_views = {{
            {upload_indices[0]->GetGPUVirtualAddress() + index_view_offset16,
             sizeof(indices16) - index_view_offset16, DXGI_FORMAT_R16_UINT},
            {upload_indices[1]->GetGPUVirtualAddress() + index_view_offset32,
             sizeof(indices32) - index_view_offset32, DXGI_FORMAT_R32_UINT},
        }};
    }

    const D3D12_COMMAND_QUEUE_DESC queue_desc{};
    ComPtr<ID3D12CommandQueue> queue;
    CHECK_HR(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue)));
    ComPtr<ID3D12CommandAllocator> allocator;
    CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    ComPtr<ID3D12GraphicsCommandList> list;
    CHECK_HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                       IID_PPV_ARGS(&list)));
    ComPtr<ID3D12Fence> fence;
    CHECK_HR(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    struct Event {
        HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ~Event() { if (handle) CloseHandle(handle); }
    } event;
    CHECK(event.handle);

    if (mode == DrawMode::VertexBuffer) {
        list->CopyBufferRegion(default_vertices.Get(), second_view_offset, upload_vertices.Get(),
                               second_upload_offset, sizeof(vertices.second));
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {default_vertices.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER};
        list->ResourceBarrier(1, &barrier);
    }

    const D3D12_VIEWPORT viewport{0, 0, static_cast<FLOAT>(width), static_cast<FLOAT>(height), 0, 1};
    const D3D12_RECT scissor{0, 0, width, height};
    const auto clear = unorm(background);
    const auto bind = [&] {
        list->SetGraphicsRootSignature(root.Get());
        list->SetPipelineState(pso.Get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &scissor);
        list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        if (mode == DrawMode::Indexed) list->IASetVertexBuffers(0, 1, &vertex_views[0]);
    };
    const auto draw_and_copy = [&](std::size_t frame) {
        const bool second_view = frame % 2 == 1;
        if (mode == DrawMode::VertexBuffer) list->IASetVertexBuffers(0, 1, &vertex_views[second_view]);
        list->ClearRenderTargetView(rtv, clear.data(), 0, nullptr);
        if (mode == DrawMode::Indexed) {
            list->IASetIndexBuffer(&index_views[second_view]);
            // The final draw must preserve the clear because its instance count is zero.
            const UINT instances = frame == colors.size() - 1 ? 0 : 2;
            list->DrawIndexedInstanced(3, instances, second_view ? 3 : 2, second_view ? -3 : 2,
                                       second_view ? 5 : 3);
        } else {
            list->DrawInstanced(3, 1, mode == DrawMode::VertexBuffer && second_view ? 1 : 0, 0);
        }
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {target.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = target.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readbacks[frame].Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint = footprint;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
    };
    const auto submit = [&](UINT64 value) {
        CHECK_HR(list->Close());
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        CHECK_HR(queue->Signal(fence.Get(), value));
        CHECK_HR(fence->SetEventOnCompletion(value, event.handle));
        CHECK(WaitForSingleObject(event.handle, 5000) == WAIT_OBJECT_0);
        return true;
    };

    bind();
    const auto first = root_values(colors[0]);
    list->SetGraphicsRoot32BitConstants(0, 4, first.data(), 0);
    draw_and_copy(0);
    const auto second = root_values(colors[1]);
    list->SetGraphicsRoot32BitConstant(0, second[0], 0);
    list->SetGraphicsRoot32BitConstants(0, 3, second.data() + 1, 1);
    draw_and_copy(1);
    CHECK(submit(1));

    CHECK_HR(allocator->Reset());
    CHECK_HR(list->Reset(allocator.Get(), nullptr));
    bind();
    const auto third = root_values(colors[2]);
    for (UINT component = 0; component < third.size(); ++component)
        list->SetGraphicsRoot32BitConstant(0, third[component], component);
    draw_and_copy(2);
    const auto fourth = root_values(colors[3]);
    // A partial update keeps the first component from the preceding draw in this recording.
    list->SetGraphicsRoot32BitConstants(0, 3, fourth.data() + 1, 1);
    draw_and_copy(3);
    CHECK(submit(2));

    const D3D12_RANGE range{0, static_cast<SIZE_T>(total)}, no_writes{};
    for (std::size_t frame = 0; frame < pixels.size(); ++frame) {
        void* mapped = nullptr;
        CHECK_HR(readbacks[frame]->Map(0, &range, &mapped));
        CHECK(mapped);
        const auto* data = static_cast<const std::uint8_t*>(mapped) + footprint.Offset;
        auto& image = pixels[frame];
        image.resize(width * height);
        for (UINT y = 0; y < height; ++y)
            std::memcpy(image.data() + y * width, data + y * footprint.Footprint.RowPitch, width * sizeof(Color));
        readbacks[frame]->Unmap(0, &no_writes);
    }
    CHECK_HR(device->GetDeviceRemovedReason());
    return true;
}

void print_color(FILE* stream, Color color) {
    std::fprintf(stream, "(%u,%u,%u,%u)", unsigned(color[0]), unsigned(color[1]),
                 unsigned(color[2]), unsigned(color[3]));
}

bool check_pixels(const char* backend, const Frames& frames, DrawMode mode,
                  const std::array<Color, colors.size()>& expected_colors = colors) {
    bool ok = true;
    for (std::size_t frame = 0; frame < frames.size(); ++frame) {
        const auto& image = frames[frame];
        CHECK(image.size() == width * height);
        const Color foreground_color = expected_colors[frame];
        const bool second_geometry = mode != DrawMode::VertexId && frame % 2 == 1;
        const bool draws_triangle = mode != DrawMode::Indexed || frame != frames.size() - 1;
        UINT foreground = 0, exterior = 0, mismatches = 0;
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                const Color actual = image[y * width + x];
                foreground += actual == foreground_color;
                exterior += actual == background;
                // Screen vertices are (16,16), (48,16), (16,48) or (52,28), (52,52), (28,52).
                // Pixel centers on the diagonal are compared byte for byte against native D3D12.
                const bool within_axes = draws_triangle &&
                    (second_geometry ? x < 52 && y < 52 : x >= 16 && y >= 16);
                const bool diagonal = within_axes && x + y == (second_geometry ? 79u : 63u);
                const bool interior = within_axes && (second_geometry ? x + y > 79 : x + y < 63);
                const Color expected = interior ? foreground_color : background;
                if (actual == expected || (diagonal && actual == foreground_color)) continue;
                if (mismatches++ == 0) {
                    std::fprintf(stderr, "%s draw %zu first unexpected pixel (%u,%u): ", backend, frame + 1, x, y);
                    print_color(stderr, actual);
                    std::fputs(" expected ", stderr);
                    print_color(stderr, expected);
                    std::fputc('\n', stderr);
                }
            }
        }
        std::printf("%s draw %zu: %u triangle pixels ", backend, frame + 1, foreground);
        print_color(stdout, foreground_color);
        std::printf(", %u background pixels ", exterior);
        print_color(stdout, background);
        std::printf(", %u coverage/color mismatches\n", mismatches);
        ok &= mismatches == 0 && exterior != 0 && (draws_triangle ? foreground != 0 : foreground == 0);
    }
    return ok;
}

bool compare_frame(const std::vector<Color>& actual, const std::vector<Color>& expected,
                   std::size_t frame, const char* reference) {
    CHECK(actual.size() == expected.size());
    const auto [actual_pixel, expected_pixel] = std::mismatch(actual.begin(), actual.end(), expected.begin());
    if (actual_pixel == actual.end()) return true;
    const auto pixel = static_cast<std::size_t>(actual_pixel - actual.begin());
    std::fprintf(stderr, "Draw %zu differs from %s at (%zu,%zu): ", frame + 1, reference,
                 pixel % width, pixel / width);
    print_color(stderr, *actual_pixel);
    std::fputs(" vs ", stderr);
    print_color(stderr, *expected_pixel);
    std::fputc('\n', stderr);
    return false;
}

bool run_lookup_draw(ID3D12Device* native, ID3D12Device* proxy,
                     D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps, const char* label,
                     const std::array<Color, colors.size()>& expected_colors,
                     DrawMode mode = DrawMode::VertexId, RootLayout layout = RootLayout::Constants) {
    std::printf("Drawing %s through shader lookup and native D3D12\n", label);
    Frames reference, translated;
    CHECK(render(native, vs, ps, false, mode, reference, layout));
    CHECK(check_pixels("D3D12", reference, mode, expected_colors));
    CHECK(render(proxy, vs, ps, true, mode, translated, layout));
    CHECK(check_pixels("Vulkan", translated, mode, expected_colors));
    for (std::size_t frame = 0; frame < reference.size(); ++frame)
        CHECK(compare_frame(translated[frame], reference[frame], frame, "native D3D12"));
    std::printf("%s: all %zu RGBA8 pixels match native D3D12 byte for byte\n",
                label, reference.size() * width * height);
    return true;
}

bool read_lookup_bytecode(const std::filesystem::path& directory, const LookupShader& shader,
                          ComPtr<ID3DBlob>& blob, D3D12_SHADER_BYTECODE& bytecode) {
    const auto path = directory / shader.filename;
    CHECK_HR(D3DReadFileToBlob(path.c_str(), &blob));
    bytecode = {blob->GetBufferPointer(), blob->GetBufferSize()};
    CHECK(bytecode.BytecodeLength >= 4 && std::memcmp(bytecode.pShaderBytecode, "DXBC", 4) == 0);
    return true;
}

bool run_shader_lookup_test(const vktest::Device& vk, const VkPhysicalDeviceProperties2& properties,
                            const VkPhysicalDeviceIDProperties& id, const std::filesystem::path& directory) {
    std::array<ComPtr<ID3DBlob>, 4> blobs;
    std::array<D3D12_SHADER_BYTECODE, blobs.size()> bytecodes;
    for (std::size_t i = 0; i < blobs.size(); ++i)
        CHECK(read_lookup_bytecode(directory, lookup_shaders[i], blobs[i], bytecodes[i]));
    const auto& [vs, rgba, bgra, unindexed] = bytecodes;
    CHECK(unindexed.BytecodeLength == bgra.BytecodeLength);
    CHECK(std::memcmp(unindexed.pShaderBytecode, bgra.pShaderBytecode, bgra.BytecodeLength) != 0);

    ComPtr<ID3D12Device> native, proxy;
    CHECK(create_native_device(id, native));
    CHECK(create_proxy_device(vk, properties.properties, proxy));
    CHECK(run_lookup_draw(native.Get(), proxy.Get(), vs, rgba, "RGBA", colors));

    {
        ComPtr<ID3D12RootSignature> root;
        ComPtr<ID3D12PipelineState> pso;
        CHECK(create_draw_pipeline(native.Get(), vs, unindexed, false, root, pso));
        std::printf("Native D3D12 accepted the unindexed DXBC (%zu bytes, same size as BGRA)\n",
                    unindexed.BytecodeLength);
        CHECK(create_draw_pipeline(proxy.Get(), vs, unindexed, false, root, pso,
                                   HRESULT_FROM_WIN32(ERROR_NOT_FOUND)));
    }

    auto bgra_colors = colors;
    for (auto& color : bgra_colors) std::swap(color[0], color[2]);
    CHECK(run_lookup_draw(native.Get(), proxy.Get(), vs, bgra, "BGRA", bgra_colors));
    proxy.Reset();
    CHECK(vk.validation_errors() == 0);
    return true;
}

bool run_indexed_test(const vktest::Device& vk, const VkPhysicalDeviceProperties2& properties,
                      const VkPhysicalDeviceIDProperties& id, const std::filesystem::path& directory) {
    ComPtr<ID3DBlob> vs_blob, ps_blob;
    D3D12_SHADER_BYTECODE vs{}, ps{};
    CHECK(read_lookup_bytecode(directory, lookup_vertex_buffer, vs_blob, vs));
    CHECK(read_lookup_bytecode(directory, lookup_rgba, ps_blob, ps));

    ComPtr<ID3D12Device> native, proxy;
    CHECK(create_native_device(id, native));
    CHECK(create_proxy_device(vk, properties.properties, proxy));
    CHECK(run_lookup_draw(native.Get(), proxy.Get(), vs, ps, "Indexed RGBA (R16_UINT and R32_UINT)",
                          colors, DrawMode::Indexed));
    proxy.Reset();
    CHECK(vk.validation_errors() == 0);
    return true;
}

constexpr UINT texture_side = 8;
constexpr UINT quad_start = 16, quad_size = 32;
enum class QuadMode { ChangeSrvSlot, SwitchBothHeaps, SwitchHeapsSeparately, BatchTwoLists, ReverseBatch,
                      SplitSubmits, GatedSubmits, QueueHandoff, SamplePreviousTarget,
                      SampleAcrossQueues, SampleAcrossQueuesClamp, FeedbackPingPong, VertexUv, VertexUvAppend };
bool has_vertex_uv(QuadMode mode) {
    return mode == QuadMode::VertexUv || mode == QuadMode::VertexUvAppend;
}
bool uses_feedback_queues(QuadMode mode) {
    return mode == QuadMode::SampleAcrossQueues || mode == QuadMode::SampleAcrossQueuesClamp ||
           mode == QuadMode::FeedbackPingPong;
}
bool samples_previous_target(QuadMode mode) {
    return mode == QuadMode::SamplePreviousTarget || uses_feedback_queues(mode);
}
bool checks_submission_order(QuadMode mode) {
    return mode == QuadMode::ReverseBatch || mode == QuadMode::SplitSubmits ||
           mode == QuadMode::GatedSubmits || mode == QuadMode::QueueHandoff;
}
struct QuadSample { UINT texture; bool clamp; };
using QuadFrames = std::vector<std::vector<Color>>;
struct QuadPass {
    QuadFrames frames;
    std::vector<Color> final_target;
};

// Distinct, asymmetric RGBA8 texels in each texture. Every component changes between frames.
Color quad_texel(UINT frame, UINT x, UINT y) {
    return {static_cast<std::uint8_t>(11 + 29 * x + 13 * frame),
            static_cast<std::uint8_t>(17 + 23 * y + 31 * frame),
            static_cast<std::uint8_t>(3 + 5 * x + 13 * y + 43 * frame),
            static_cast<std::uint8_t>(229 - 3 * x - 7 * y - 47 * frame)};
}

struct QuadHeap {
    ComPtr<ID3D12DescriptorHeap> heap;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
    UINT stride = 0;

    bool create(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool xbox_abi) {
        const bool visible = type != D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        const D3D12_DESCRIPTOR_HEAP_DESC desc{type, count, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
                                                                  : D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        CHECK_HR(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)));
        stride = device->GetDescriptorHandleIncrementSize(type);
        if (xbox_abi) {
            CHECK(rt::d3d12_xs::is_heap_proxy(heap.Get()));
            // The Xbox heap ABI returns each handle in RAX, unlike the native C++ struct return.
            const auto* vtable = *reinterpret_cast<void***>(heap.Get());
            using GetHandle = UINT64(WINAPI*)(ID3D12DescriptorHeap*);
            cpu.ptr = reinterpret_cast<GetHandle>(vtable[9])(heap.Get());
            if (visible) gpu.ptr = reinterpret_cast<GetHandle>(vtable[10])(heap.Get());
        } else {
            cpu = heap->GetCPUDescriptorHandleForHeapStart();
            if (visible) gpu = heap->GetGPUDescriptorHandleForHeapStart();
        }
        CHECK(cpu.ptr && (!visible || gpu.ptr) && stride);
        return true;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu_slot(UINT slot) const { return {cpu.ptr + SIZE_T(slot) * stride}; }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_slot(UINT slot) const { return {gpu.ptr + UINT64(slot) * stride}; }
};

bool quad_upload(copycmp::Run& run, const void* data, SIZE_T size, copycmp::Ptr<ID3D12Resource>& buffer) {
    CHECK(run.buffer(D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ, buffer));
    void* mapped = nullptr;
    const D3D12_RANGE no_reads{}, written{0, size};
    CHECK_HR(buffer->Map(0, &no_reads, &mapped));
    std::memcpy(mapped, data, size);
    buffer->Unmap(0, &written);
    return true;
}

bool quad_footprint(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc,
                    D3D12_PLACED_SUBRESOURCE_FOOTPRINT& placed, UINT64& bytes) {
    device->GetCopyableFootprints(&desc, 0, 1, 0, &placed, nullptr, nullptr, &bytes);
    CHECK(placed.Footprint.Width == desc.Width && placed.Footprint.Height == desc.Height);
    CHECK(placed.Footprint.RowPitch >= desc.Width * sizeof(Color));
    CHECK(bytes != UINT64_MAX && bytes >= placed.Offset +
          (desc.Height - 1) * UINT64(placed.Footprint.RowPitch) + desc.Width * sizeof(Color));
    return true;
}

bool upload_quad_texture(copycmp::Run& run, const D3D12_RESOURCE_DESC& desc, UINT pattern,
                         ID3D12Resource* texture, copycmp::Ptr<ID3D12Resource>& upload) {
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> placed{};
    UINT64 bytes = 0;
    CHECK(desc.MipLevels >= 1 && desc.MipLevels <= placed.size());
    run.device->GetCopyableFootprints(&desc, 0, desc.MipLevels, 0, placed.data(), nullptr, nullptr, &bytes);
    CHECK(bytes && bytes != UINT64_MAX);
    std::vector<std::uint8_t> data(static_cast<size_t>(bytes), 0xcd);
    for (UINT mip = 0; mip < desc.MipLevels; ++mip) {
        const auto& footprint = placed[mip];
        const auto& f = footprint.Footprint;
        CHECK(f.Width == desc.Width >> mip && f.Height == desc.Height >> mip);
        CHECK(f.RowPitch >= f.Width * sizeof(Color) && footprint.Offset +
              (f.Height - 1) * UINT64(f.RowPitch) + f.Width * sizeof(Color) <= bytes);
        for (UINT y = 0; y < f.Height; ++y) {
            auto* row = data.data() + footprint.Offset + y * f.RowPitch;
            for (UINT x = 0; x < f.Width; ++x) {
                // A default point-clamp sampler would read the solid base mip instead of this pattern.
                const Color color = mip + 1 == desc.MipLevels ? quad_texel(pattern, x, y) : Color{255, 0, 255, 0};
                std::memcpy(row + x * sizeof(Color), color.data(), sizeof(color));
            }
        }
    }
    CHECK(quad_upload(run, data.data(), data.size(), upload));
    for (UINT mip = 0; mip < desc.MipLevels; ++mip) {
        const auto src = copycmp::foot_loc(upload.p, placed[mip]);
        const auto dst = copycmp::sub_loc(texture, mip);
        run.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    run.barrier(texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return true;
}

bool read_quad_pixels(ID3D12Resource* buffer, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& foot,
                      UINT64 bytes, std::vector<Color>& pixels) {
    const D3D12_RANGE range{0, static_cast<SIZE_T>(bytes)}, no_writes{};
    void* mapped = nullptr;
    CHECK_HR(buffer->Map(0, &range, &mapped));
    pixels.resize(width * height);
    const auto* first = static_cast<const std::uint8_t*>(mapped) + foot.Offset;
    for (UINT y = 0; y < height; ++y)
        std::memcpy(pixels.data() + y * width, first + y * foot.Footprint.RowPitch, width * sizeof(Color));
    buffer->Unmap(0, &no_writes);
    return true;
}

std::string submit_quad_order(copycmp::Run& run, QuadMode mode, ID3D12CommandList* draws[2],
                              ID3D12CommandList* observer) {
    if (mode == QuadMode::QueueHandoff) return execute_quad_handoff(run, draws[0], draws[1], observer);
    if (mode == QuadMode::GatedSubmits) return execute_gated_quad_submits(run, draws[0], draws[1], observer);
    if (mode == QuadMode::ReverseBatch) {
        const auto error = run.execute_and_wait(2, draws);
        return error.empty() ? run.execute_and_wait(1, &observer) : error;
    }
    // Snapshot the common surface after both singleton draw submissions, before signaling the only fence.
    std::string error = run.execute(1, &draws[0]);
    if (error.empty()) error = run.execute(1, &draws[1]);
    if (error.empty()) error = run.execute(1, &observer);
    error = run.finish_submissions(error);
    if (error.empty())
        std::printf("%s: ExecuteCommandLists(1) draw, ExecuteCommandLists(1) draw, copy-only submission; "
                    "final fence %llu completed\n", run.ours ? "ReCity" : "Native", run.value);
    return error;
}

// Per-list snapshots identify the draws. A separate copy of the shared target identifies the last writer.
bool check_batch_order(copycmp::Run& run, QuadMode mode, ID3D12GraphicsCommandList* list_b, ID3D12Resource* target,
                       const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& foot, UINT64 bytes,
                       const std::vector<copycmp::Ptr<ID3D12Resource>>& readbacks, std::vector<QuadPass>& passes) {
    copycmp::Ptr<ID3D12Resource> final_readback;
    CHECK(run.buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST, final_readback));
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> copy;
    CHECK_HR(run.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
    CHECK_HR(run.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
                                           IID_PPV_ARGS(&copy)));
    const auto src = copycmp::sub_loc(target, 0);
    const auto dst = copycmp::foot_loc(final_readback.p, foot);
    copy->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    CHECK_HR(copy->Close());

    const char* backend = run.ours ? "ReCity" : "Native";
    ID3D12CommandList* draws[]{list_b, run.list.p};
    for (UINT last = 0; last < 2; ++last) {
        // Submit the same two closed lists in reverse first, then in recording order as the control.
        if (last == 1) std::swap(draws[0], draws[1]);
        const char* order = last == 0 ? "[B,A]" : "[A,B]";
        const auto error = submit_quad_order(run, mode, draws, copy.Get());
        if (!error.empty()) std::fprintf(stderr, "%s submissions %s: %s\n", backend, order, error.c_str());
        CHECK(error.empty());
        auto& pass = last == 0 ? passes.front() : passes.emplace_back();
        pass.frames.resize(readbacks.size());
        for (UINT i = 0; i < readbacks.size(); ++i)
            CHECK(read_quad_pixels(readbacks[i].p, foot, bytes, pass.frames[i]));
        CHECK(pass.frames[0] != pass.frames[1]);
        CHECK(read_quad_pixels(final_readback.p, foot, bytes, pass.final_target));
        CHECK(compare_frame(pass.final_target, pass.frames[last], last, "last draw"));
        std::printf("%s %s: shared surface matches %s (%zu pixels)\n", backend, order,
                    last == 0 ? "A/WRAP" : "B/CLAMP", pass.final_target.size());
    }
    return true;
}

bool draw_textured_quad(ID3D12Device* device, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps,
                        bool xbox_abi, QuadMode mode, std::span<const QuadSample> samples, std::vector<QuadPass>& passes) {
    const bool vertex_uv = has_vertex_uv(mode);
    const bool switch_heaps = mode != QuadMode::ChangeSrvSlot && !vertex_uv;
    auto& frames = passes.emplace_back().frames;
    frames.resize(samples.size());
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    struct TexturedVertex { float prefix, x, y, u, v, suffix; };
    std::array<D3D12_INPUT_ELEMENT_DESC, 2> elements{{
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(TexturedVertex, x), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(TexturedVertex, u), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    }};
    if (mode == QuadMode::VertexUvAppend) elements[1].AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
    else std::swap(elements[0], elements[1]);
    CHECK(create_draw_pipeline(device, vs, ps, true, root, pso, S_OK, RootLayout::Tables,
                               {elements.data(), vertex_uv ? elements.size() : 0}));
    copycmp::Run run;
    CHECK(run.init(device, xbox_abi));
    const bool ordered = checks_submission_order(mode);
    const bool sample_previous = samples_previous_target(mode);
    const bool separate_lists = mode == QuadMode::BatchTwoLists || ordered || sample_previous;
    const size_t extra_count = separate_lists ? samples.size() - 1 : 0;
    std::vector<ComPtr<ID3D12CommandAllocator>> allocators(extra_count);
    std::vector<ComPtr<ID3D12GraphicsCommandList>> extra_lists(extra_count);
    for (size_t i = 0; i < extra_count; ++i) {
        CHECK_HR(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocators[i])));
        CHECK_HR(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[i].Get(), nullptr,
                                           IID_PPV_ARGS(&extra_lists[i])));
    }
    QuadHeap views, samplers, second_views, second_samplers, rtv;
    CHECK(views.create(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, xbox_abi));
    CHECK(samplers.create(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2, xbox_abi));
    if (switch_heaps) {
        CHECK(second_views.create(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, xbox_abi));
        CHECK(second_samplers.create(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2, xbox_abi));
        CHECK(views.gpu.ptr != second_views.gpu.ptr && samplers.gpu.ptr != second_samplers.gpu.ptr);
    }
    CHECK(rtv.create(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, sample_previous ? 2 : 1, xbox_abi));

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = desc.Height = switch_heaps ? 2 * texture_side : texture_side;
    desc.MipLevels = switch_heaps ? 2 : 1;
    desc.DepthOrArraySize = 1;
    desc.SampleDesc.Count = 1;
    desc.Format = format;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = desc.MipLevels;
    std::array<copycmp::Ptr<ID3D12Resource>, 2> textures, uploads;
    std::vector<copycmp::Ptr<ID3D12Resource>> readbacks(frames.size());
    for (UINT i = 0; i < textures.size(); ++i) {
        CHECK(run.texture(desc, D3D12_RESOURCE_STATE_COPY_DEST, textures[i]));
        CHECK(upload_quad_texture(run, desc, i, textures[i].p, uploads[i]));
        device->CreateShaderResourceView(textures[i].p, &srv, views.cpu_slot(i + 1));
    }
    // A stale resource-heap base selects the second pattern even on the first draw.
    device->CreateShaderResourceView(textures[1].p, &srv, views.cpu_slot(0));
    if (switch_heaps) {
        device->CreateShaderResourceView(textures[0].p, &srv, second_views.cpu_slot(0));
        device->CreateShaderResourceView(textures[1].p, &srv, second_views.cpu_slot(1));
    }
    D3D12_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MinLOD = switch_heaps ? 1.0f : 0.0f;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    device->CreateSampler(&sampler, samplers.cpu_slot(0));
    if (switch_heaps) device->CreateSampler(&sampler, second_samplers.cpu_slot(1));
    sampler.AddressU = sampler.AddressV = mode == QuadMode::SampleAcrossQueuesClamp
        ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    if (sample_previous) sampler.MinLOD = 0.0f;
    device->CreateSampler(&sampler, samplers.cpu_slot(1));
    if (switch_heaps) device->CreateSampler(&sampler, second_samplers.cpu_slot(0));

    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    copycmp::Ptr<ID3D12Resource> target;
    CHECK(run.texture(desc, ordered ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_RENDER_TARGET, target));
    device->CreateRenderTargetView(target.p, nullptr, rtv.cpu);
    copycmp::Ptr<ID3D12Resource> consumer_target;
    if (sample_previous) {
        CHECK(run.texture(desc, D3D12_RESOURCE_STATE_RENDER_TARGET, consumer_target));
        device->CreateRenderTargetView(consumer_target.p, nullptr, rtv.cpu_slot(1));
        srv.Texture2D.MipLevels = desc.MipLevels;
        device->CreateShaderResourceView(target.p, &srv, views.cpu_slot(1));
        if (mode == QuadMode::FeedbackPingPong)
            device->CreateShaderResourceView(consumer_target.p, &srv, views.cpu_slot(2));
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT read_foot{};
    UINT64 read_bytes = 0;
    CHECK(quad_footprint(device, desc, read_foot, read_bytes));
    for (auto& rb : readbacks)
        CHECK(run.buffer(D3D12_HEAP_TYPE_READBACK, read_bytes, D3D12_RESOURCE_STATE_COPY_DEST, rb));

    // The POSITION0 input starts one float into the vertex. Consecutive non-indexed triples cannot make the quad.
    constexpr float quad_vertices[][3]{{9,-1,1}, {9,1,-1}, {9,1,1}, {9,-1,-1}};
    constexpr std::uint16_t indices[]{0,2,1, 0,1,3};
    copycmp::Ptr<ID3D12Resource> vb, ib;
    // The second view rotates only the texture coordinates. The clip positions and guard values are identical.
    constexpr TexturedVertex textured[2][4]{
        {{9,-1, 1,0,0,-7}, {9, 1,-1,1,1,-7}, {9, 1, 1,1,0,-7}, {9,-1,-1,0,1,-7}},
        {{9,-1, 1,0,1,-7}, {9, 1,-1,1,0,-7}, {9, 1, 1,0,0,-7}, {9,-1,-1,1,1,-7}},
    };
    if (vertex_uv) CHECK(quad_upload(run, textured, sizeof(textured), vb));
    else CHECK(quad_upload(run, quad_vertices, sizeof(quad_vertices), vb));
    CHECK(quad_upload(run, indices, sizeof(indices), ib));
    if (ordered) {
        // Upload both textures before either draw. The two lists can then be replayed in either order.
        const std::string error = run.submit();
        if (!error.empty()) std::fprintf(stderr, "Texture setup: %s\n", error.c_str());
        CHECK(error.empty());
        CHECK_HR(run.allocator->Reset());
        CHECK_HR(run.list->Reset(run.allocator.p, nullptr));
    }
    const D3D12_VERTEX_BUFFER_VIEW vv{vb->GetGPUVirtualAddress(),
        vertex_uv ? UINT(sizeof(textured[0])) : UINT(sizeof(quad_vertices)),
        vertex_uv ? UINT(sizeof(TexturedVertex)) : UINT(sizeof(quad_vertices[0]))};
    const D3D12_INDEX_BUFFER_VIEW iv{ib->GetGPUVirtualAddress(), sizeof(indices), DXGI_FORMAT_R16_UINT};
    const D3D12_VIEWPORT viewport{quad_start, quad_start, quad_size, quad_size, 0, 1};
    const D3D12_RECT scissor{0, 0, width, height};
    const auto clear = unorm(background);
    for (UINT frame = 0; frame < frames.size(); ++frame) {
        auto* list = separate_lists && frame > 0 ? extra_lists[frame - 1].Get() : run.list.p;
        const bool consumer = sample_previous && frame > 0;
        const UINT target_slot = sample_previous ? frame % 2 : 0;
        auto* draw_target = target_slot == 1 ? consumer_target.p : target.p;
        const auto draw_rtv = rtv.cpu_slot(target_slot);
        const QuadSample sample = samples[frame];
        const QuadHeap& active_views = switch_heaps && sample.texture == 1 ? second_views : views;
        const QuadHeap& active_samplers = !consumer && sample.clamp ? second_samplers : samplers;
        if (sample_previous && frame >= 2)
            copycmp::transition(list, draw_target, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        else if ((frame && !consumer) || ordered)
            copycmp::transition(list, draw_target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (frame == 0 || separate_lists) {
            list->SetGraphicsRootSignature(root.Get());
            list->SetPipelineState(pso.Get());
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->IASetIndexBuffer(&iv);
            list->RSSetViewports(1, &viewport);
            list->RSSetScissorRects(1, &scissor);
            list->OMSetRenderTargets(1, &draw_rtv, FALSE, nullptr);
        }
        if (frame == 0 || separate_lists || vertex_uv) {
            auto view = vv;
            if (vertex_uv) view.BufferLocation += UINT64(frame) * view.SizeInBytes;
            list->IASetVertexBuffers(0, 1, &view);
        }
        list->ClearRenderTargetView(draw_rtv, clear.data(), 0, nullptr);
        if (frame == 0 || switch_heaps) {
            // SetDescriptorHeaps replaces the complete set. Reissue both tables even when
            // one heap object and its table handle stay identical to the previous draw.
            ID3D12DescriptorHeap* heaps[]{active_views.heap.Get(), active_samplers.heap.Get()};
            list->SetDescriptorHeaps(2, heaps);
            list->SetGraphicsRootDescriptorTable(1, active_samplers.gpu_slot(1));
        }
        const UINT source_slot = consumer ? 1 + (frame - 1) % 2 : (switch_heaps ? 1 : 1 + sample.texture);
        if (mode == QuadMode::SwitchHeapsSeparately || separate_lists)
            std::printf("%s draw %u: list %p, SRV slot %u table 0x%llx, sampler table 0x%llx, RTV slot %u\n",
                        xbox_abi ? "ReCity" : "Native", frame + 1, static_cast<void*>(list), source_slot,
                        active_views.gpu_slot(source_slot).ptr, active_samplers.gpu_slot(1).ptr, target_slot);
        list->SetGraphicsRootDescriptorTable(0, active_views.gpu_slot(source_slot));
        list->DrawIndexedInstanced(6, 1, 0, 0, 0);
        copycmp::transition(list, draw_target, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const auto src = copycmp::sub_loc(draw_target, 0);
        const auto dst = copycmp::foot_loc(readbacks[frame].p, read_foot);
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        if (sample_previous && frame + 1 < frames.size())
            copycmp::transition(list, draw_target, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }
    std::string error;
    if (separate_lists) {
        std::vector<ID3D12CommandList*> lists{run.list.p};
        CHECK_HR(run.list->Close());
        for (const auto& list : extra_lists) {
            CHECK_HR(list->Close());
            lists.push_back(list.Get());
        }
        if (ordered) return check_batch_order(run, mode, extra_lists.front().Get(), target.p, read_foot, read_bytes, readbacks, passes);
        if (uses_feedback_queues(mode)) {
            error = execute_quad_feedback_queues(run, lists);
        } else if (sample_previous) {
            error = run.execute(1, &lists[0]);
            if (error.empty()) error = run.execute(1, &lists[1]);
            error = run.finish_submissions(error);
        } else {
            error = run.execute_and_wait(static_cast<UINT>(lists.size()), lists.data());
        }
    } else {
        error = run.submit();
    }
    if (!error.empty()) std::fprintf(stderr, "Quad submit: %s\n", error.c_str());
    CHECK(error.empty());
    if (mode == QuadMode::SamplePreviousTarget) {
        std::printf("%s producer then consumer submitted separately; fence %llu reached\n",
                    xbox_abi ? "ReCity" : "Native", run.value);
    } else if (mode == QuadMode::BatchTwoLists) {
        std::printf("%s ExecuteCommandLists(2) completed in one batch; fence %llu reached\n",
                    xbox_abi ? "ReCity" : "Native", run.value);
    }
    for (UINT frame = 0; frame < frames.size(); ++frame)
        CHECK(read_quad_pixels(readbacks[frame].p, read_foot, read_bytes, frames[frame]));
    return true;
}

Color quad_sample(UINT pattern, UINT x, UINT y, bool clamp) {
    // Pixel centres span signed UVs from -1 to 1. Each texel covers two pixels per axis.
    constexpr int side = texture_side;
    const auto address = [clamp](int texel) -> UINT {
        if (clamp) return static_cast<UINT>(std::clamp(texel, 0, side - 1));
        return static_cast<UINT>((texel + side) % side);
    };
    return quad_texel(pattern, address(int(x / 2) - side), address(side - 1 - int(y / 2)));
}

std::vector<Color> quad_feedback_reference(const std::vector<Color>& producer, bool clamp) {
    std::vector<Color> pixels(width * height, background);
    const auto address = [clamp](UINT position, UINT size) -> UINT {
        // The interpolated UV runs from -1 to 1 across the quad.
        const int texel = static_cast<int>((2 * position + 1) * size / quad_size) - static_cast<int>(size);
        return clamp ? static_cast<UINT>(std::clamp(texel, 0, static_cast<int>(size) - 1))
                     : static_cast<UINT>(texel + static_cast<int>(size)) % size;
    };
    for (UINT y = 0; y < quad_size; ++y) {
        for (UINT x = 0; x < quad_size; ++x) {
            const UINT source_x = address(x, width);
            const UINT source_y = address(quad_size - 1 - y, height);
            pixels[(quad_start + y) * width + quad_start + x] = producer[source_y * width + source_x];
        }
    }
    return pixels;
}

bool run_textured_quad(const vktest::Device& vk, const VkPhysicalDeviceProperties2& properties,
                       const VkPhysicalDeviceIDProperties& id, const std::filesystem::path& directory,
                       QuadMode mode) {
    const bool vertex_uv = has_vertex_uv(mode);
    const bool switch_heaps = mode != QuadMode::ChangeSrvSlot && !vertex_uv;
    constexpr QuadSample srv_slots[]{{0, false}, {1, false}};
    constexpr QuadSample same_texture[]{{0, false}, {0, false}};
    constexpr QuadSample both_heaps[]{{0, false}, {1, true}};
    constexpr QuadSample feedback[]{{1, true}, {0, false}};
    constexpr QuadSample feedback_clamp[]{{1, true}, {0, true}};
    constexpr QuadSample feedback_ping_pong[]{{1, true}, {0, false}, {0, false}, {0, false}};
    constexpr QuadSample round_trip[]{{0, false}, {1, false}, {1, true}, {0, true}, {0, false}};
    std::span<const QuadSample> samples = srv_slots;
    if (vertex_uv) samples = same_texture;
    if (mode == QuadMode::SwitchBothHeaps || mode == QuadMode::BatchTwoLists || checks_submission_order(mode))
        samples = both_heaps;
    if (mode == QuadMode::SwitchHeapsSeparately) samples = round_trip;
    if (samples_previous_target(mode)) samples = feedback;
    if (mode == QuadMode::SampleAcrossQueuesClamp) samples = feedback_clamp;
    if (mode == QuadMode::FeedbackPingPong) samples = feedback_ping_pong;
    ComPtr<ID3DBlob> vs_blob, ps_blob;
    D3D12_SHADER_BYTECODE vs{}, ps{};
    const auto& quad_vs = mode == QuadMode::VertexUvAppend ? lookup_uv_first : (vertex_uv ? lookup_uv_vs : lookup_quad_vs);
    CHECK(read_lookup_bytecode(directory, quad_vs, vs_blob, vs));
    CHECK(read_lookup_bytecode(directory, lookup_quad_ps, ps_blob, ps));
    QuadFrames expected(samples.size());
    std::vector<QuadPass> native, translated;
    for (UINT frame = 0; frame < expected.size(); ++frame) {
        if (samples_previous_target(mode) && frame > 0) {
            expected[frame] = quad_feedback_reference(expected[frame - 1], samples[frame].clamp);
            continue;
        }
        expected[frame].assign(width * height, background);
        for (UINT y = 0; y < quad_size; ++y) {
            for (UINT x = 0; x < quad_size; ++x) {
                expected[frame][(quad_start + y) * width + quad_start + x] =
                    vertex_uv ? quad_texel(0, (frame ? y : x) * texture_side / quad_size,
                                            (frame ? quad_size - 1 - x : y) * texture_side / quad_size)
                              : quad_sample(samples[frame].texture, x, y, samples[frame].clamp);
            }
        }
    }
    std::optional<QuadSubmitTrace> trace;
    if (uses_feedback_queues(mode)) trace.emplace(vk.instance_proc, vk.device_proc);
    ComPtr<ID3D12Device> host, proxy;
    CHECK(create_native_device(id, host));
    CHECK(draw_textured_quad(host.Get(), vs, ps, false, mode, samples, native));
    for (const auto& pass : native) {
        CHECK(pass.frames.size() == expected.size());
        for (UINT frame = 0; frame < expected.size(); ++frame)
            CHECK(compare_frame(pass.frames[frame], expected[frame], frame, "native D3D12 versus CPU"));
    }
    if (vertex_uv) std::puts("Native D3D12: both vertex-UV frames match the CPU reference (4096 RGBA8 pixels each)");
    CHECK(create_proxy_device(vk, properties.properties, proxy, trace ? trace->instance_proc() : nullptr));
    CHECK(draw_textured_quad(proxy.Get(), vs, ps, true, mode, samples, translated));
    if (trace) CHECK(trace->check_handoffs(samples.size()));
    const bool ordered = checks_submission_order(mode);
    CHECK(native.size() == (ordered ? 2u : 1u) && native.size() == translated.size());
    for (UINT pass = 0; pass < native.size(); ++pass) {
        for (UINT position = 0; position < expected.size(); ++position) {
            const UINT frame = ordered && pass == 0 ? 1 - position : position;
            CHECK(compare_frame(translated[pass].frames[frame], expected[frame], frame, "CPU point-sampling reference"));
            CHECK(compare_frame(translated[pass].frames[frame], native[pass].frames[frame], frame, "native D3D12"));
            const QuadSample sample = samples[frame];
            const char* source = samples_previous_target(mode) && frame > 0 ? "previous render target" :
                                 (sample.texture ? "texture B" : "texture A");
            std::printf("Pass %u frame %u: %s, %s, %u sampled and %u clear RGBA8 pixels; "
                        "CPU, D3D12 and Vulkan match byte for byte\n", pass + 1, position + 1, source,
                        sample.clamp ? "CLAMP" : "WRAP", quad_size * quad_size, width * height - quad_size * quad_size);
        }
        if (ordered) {
            CHECK(compare_frame(native[pass].final_target, expected[pass], pass, "CPU final target"));
            CHECK(compare_frame(translated[pass].final_target, native[pass].final_target, pass, "native D3D12 final target"));
            std::printf("Pass %u final surface: all %u RGBA8 pixels match native D3D12 and CPU\n", pass + 1, width * height);
        }
    }
    const auto& native_frames = native.front().frames;
    const auto& proxy_frames = translated.front().frames;
    if (vertex_uv) {
        UINT changed = 0;
        for (size_t i = 0; i < proxy_frames[0].size(); ++i)
            changed += proxy_frames[0][i] != proxy_frames[1][i];
        CHECK(changed == quad_size * quad_size);
        std::printf("POSITION0 at byte 4, TEXCOORD0 at byte 12, stride 24 (%s). Changing only UVs "
                    "rotated all %u textured pixels and preserved %u background pixels.\n",
                    mode == QuadMode::VertexUvAppend ? "appended UV" : "reversed layout order",
                    changed, width * height - changed);
    } else if (mode == QuadMode::SwitchHeapsSeparately) {
        for (UINT frame = 1; frame < samples.size(); ++frame) {
            const bool texture_changed = samples[frame].texture != samples[frame - 1].texture;
            CHECK(texture_changed != (samples[frame].clamp != samples[frame - 1].clamp));
            UINT changed = 0;
            for (size_t i = 0; i < proxy_frames[frame].size(); ++i)
                changed += proxy_frames[frame][i] != proxy_frames[frame - 1][i];
            std::printf("Frames %u to %u: %u RGBA8 pixels changed after switching only the %s heap\n",
                        frame, frame + 1, changed, texture_changed ? "SRV" : "sampler");
            // All 32x32 samples distinguish A from B. For WRAP vs CLAMP, 18 positions
            // on each axis select the same texel, so 18x18 samples retain their color.
            CHECK(changed == (texture_changed ? quad_size * quad_size : quad_size * quad_size - 18u * 18u));
        }
        CHECK(compare_frame(native_frames.back(), native_frames.front(), samples.size() - 1, "native frame 1"));
        CHECK(compare_frame(proxy_frames.back(), proxy_frames.front(), samples.size() - 1, "ReCity frame 1"));
        std::printf("Frames 1 and %zu: all %u RGBA8 pixels match byte for byte on native D3D12 and ReCity\n",
                    samples.size(), width * height);
    } else if (samples_previous_target(mode)) {
        for (UINT frame = 1; frame < samples.size(); ++frame) {
            const auto other_address = quad_feedback_reference(expected[frame - 1], !samples[frame].clamp);
            UINT changed = 0, producer_colors = 0, address_differences = 0;
            for (size_t i = 0; i < proxy_frames[frame].size(); ++i) {
                changed += proxy_frames[frame][i] != proxy_frames[frame - 1][i];
                producer_colors += proxy_frames[frame][i] != background;
                address_differences += proxy_frames[frame][i] != other_address[i];
            }
            CHECK(changed > 0 && producer_colors > 0 && address_differences > 0);
            for (UINT prior = 0; prior < frame; ++prior) CHECK(proxy_frames[frame] != proxy_frames[prior]);
            std::printf("Frame %u: %u producer-colored pixels, %u differ from previous frame, "
                        "%u distinguish WRAP from CLAMP\n", frame + 1, producer_colors, changed, address_differences);
        }
    } else if (switch_heaps) {
        UINT changed_by_sampler = 0, changed_by_texture = 0;
        for (UINT y = 0; y < quad_size; ++y) {
            for (UINT x = 0; x < quad_size; ++x) {
                const Color& pixel = proxy_frames[1][(quad_start + y) * width + quad_start + x];
                changed_by_sampler += pixel != quad_sample(1, x, y, false);
                changed_by_texture += pixel != quad_sample(0, x, y, true);
            }
        }
        std::printf("B/CLAMP: %u pixels distinguish CLAMP from stale WRAP, %u distinguish the new texture "
                    "from the old texture with CLAMP\n", changed_by_sampler, changed_by_texture);
        CHECK(changed_by_sampler > 0 && changed_by_texture == quad_size * quad_size);
    } else {
        // A root signature can declare tables used by other PSOs. This color shader reads only b0.
        ComPtr<ID3DBlob> color_vs_blob, color_ps_blob;
        D3D12_SHADER_BYTECODE color_vs{}, color_ps{};
        CHECK(read_lookup_bytecode(directory, lookup_vertex_buffer, color_vs_blob, color_vs));
        CHECK(read_lookup_bytecode(directory, lookup_rgba, color_ps_blob, color_ps));
        CHECK(run_lookup_draw(host.Get(), proxy.Get(), color_vs, color_ps, "Unbound unused SRV and sampler tables",
                              colors, DrawMode::Indexed, RootLayout::ConstantsAndTables));
    }
    proxy.Reset();
    std::printf("Vulkan validation errors: %u (%s)\n", vk.validation_errors(), vk.validation ? "on" : "off");
    CHECK(vk.validation_errors() == 0);
    return true;
}

#include "d3d12_bptc_sampling.h"

bool run_test(const vktest::Device& vk, const VkPhysicalDeviceProperties2& properties,
              const VkPhysicalDeviceIDProperties& id, const wchar_t* vs_path, const wchar_t* ps_path,
              bool use_vertex_buffer) {
    std::vector<std::uint32_t> vs_words, ps_words;
    CHECK(read_words(vs_path, vs_words) && read_words(ps_path, ps_words));
    const auto vs_blob = rt::d3d12::translated_shader_blob(vs_words, VK_SHADER_STAGE_VERTEX_BIT);
    const auto ps_blob = rt::d3d12::translated_shader_blob(ps_words, VK_SHADER_STAGE_FRAGMENT_BIT);
    CHECK(!vs_blob.empty() && !ps_blob.empty());

    ComPtr<ID3D12Device> native;
    CHECK(create_native_device(id, native));
    ComPtr<ID3DBlob> native_vs, native_ps;
    CHECK(compile_hlsl(use_vertex_buffer ? "vs_vertex_buffer" : "vs_main", "vs_5_0", native_vs));
    CHECK(compile_hlsl("ps_main", "ps_5_0", native_ps));
    const D3D12_SHADER_BYTECODE native_ps_code{native_ps->GetBufferPointer(), native_ps->GetBufferSize()};
    const auto mode = use_vertex_buffer ? DrawMode::VertexBuffer : DrawMode::VertexId;
    Frames reference;
    CHECK(render(native.Get(), {native_vs->GetBufferPointer(), native_vs->GetBufferSize()},
                               native_ps_code, false, mode, reference));
    CHECK(check_pixels("D3D12", reference, mode));
    if (use_vertex_buffer) {
        ComPtr<ID3DBlob> vertex_id_vs;
        CHECK(compile_hlsl("vs_main", "vs_5_0", vertex_id_vs));
        Frames vertex_id_reference;
        CHECK(render(native.Get(), {vertex_id_vs->GetBufferPointer(), vertex_id_vs->GetBufferSize()},
                                   native_ps_code, false, DrawMode::VertexId, vertex_id_reference));
        for (std::size_t frame = 0; frame < reference.size(); frame += 2)
            CHECK(compare_frame(reference[frame], vertex_id_reference[frame], frame, "native D3D12 SV_VertexID"));
        std::puts("First vertex buffer geometry matches the native D3D12 SV_VertexID triangle byte for byte");
    }

    ComPtr<ID3D12Device> proxy;
    CHECK(create_proxy_device(vk, properties.properties, proxy));
    Frames translated;
    std::puts("Drawing on the Vulkan-backed Xbox D3D12 proxy");
    CHECK(render(proxy.Get(), {vs_blob.data(), vs_blob.size() * sizeof(std::uint32_t)},
                              {ps_blob.data(), ps_blob.size() * sizeof(std::uint32_t)},
                              true, mode, translated));
    CHECK(check_pixels("Vulkan", translated, mode));
    proxy.Reset();
    CHECK(vk.validation_errors() == 0);

    bool match = true;
    for (std::size_t frame = 0; frame < reference.size(); ++frame)
        match &= compare_frame(translated[frame], reference[frame], frame, "native D3D12");
    if (match) std::printf("All %zu RGBA8 pixels match native D3D12 byte for byte\n", colors.size() * width * height);
    return match;
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wcscmp(argv[1], L"--emit-dxbc") == 0)
        return emit_lookup_dxbc(argv[2]) ? 0 : 1;
    const bool shader_lookup = argc == 3 && std::wcscmp(argv[1], L"--shader-lookup") == 0;
    const bool bptc = argc == 7 && std::wcscmp(argv[1], L"--sample-bptc-dds") == 0;
    const bool indexed = argc == 3 && std::wcscmp(argv[1], L"--indexed") == 0;
    std::optional<QuadMode> quad;
    if (argc == 3) {
        if (std::wcscmp(argv[1], L"--textured-quad") == 0) quad = QuadMode::ChangeSrvSlot;
        else if (std::wcscmp(argv[1], L"--vertex-uv") == 0) quad = QuadMode::VertexUv;
        else if (std::wcscmp(argv[1], L"--vertex-uv-append") == 0) quad = QuadMode::VertexUvAppend;
        else if (std::wcscmp(argv[1], L"--heap-switch") == 0) quad = QuadMode::SwitchBothHeaps;
        else if (std::wcscmp(argv[1], L"--separate-heap-switches") == 0) quad = QuadMode::SwitchHeapsSeparately;
        else if (std::wcscmp(argv[1], L"--batch-two-lists") == 0) quad = QuadMode::BatchTwoLists;
        else if (std::wcscmp(argv[1], L"--reverse-batch") == 0) quad = QuadMode::ReverseBatch;
        else if (std::wcscmp(argv[1], L"--split-submits") == 0) quad = QuadMode::SplitSubmits;
        else if (std::wcscmp(argv[1], L"--gated-submits") == 0) quad = QuadMode::GatedSubmits;
        else if (std::wcscmp(argv[1], L"--queue-handoff") == 0) quad = QuadMode::QueueHandoff;
        else if (std::wcscmp(argv[1], L"--sample-previous-target") == 0) quad = QuadMode::SamplePreviousTarget;
        else if (std::wcscmp(argv[1], L"--sample-across-queues") == 0) quad = QuadMode::SampleAcrossQueues;
        else if (std::wcscmp(argv[1], L"--sample-across-queues-clamp") == 0) quad = QuadMode::SampleAcrossQueuesClamp;
        else if (std::wcscmp(argv[1], L"--feedback-ping-pong") == 0) quad = QuadMode::FeedbackPingPong;
    }
    const bool use_vertex_buffer = argc == 4 && std::wcscmp(argv[3], L"--vertex-buffer") == 0;
    if (argc != 3 && !use_vertex_buffer && !bptc) {
        std::fputs("usage: d3d12_triangle_test <translated VS.spv> <translated PS.spv> [--vertex-buffer]\n"
                   "       d3d12_triangle_test --emit-dxbc <fixture directory>\n"
                   "       d3d12_triangle_test --shader-lookup <fixture directory>\n"
                   "       d3d12_triangle_test --sample-bptc-dds <shader directory> <UF16.dds> <SF16.dds> <BC7.dds> <sRGB.dds>\n"
                   "       d3d12_triangle_test --indexed <fixture directory>\n"
                   "       d3d12_triangle_test --textured-quad <fixture directory>\n"
                   "       d3d12_triangle_test --vertex-uv|--vertex-uv-append <fixture directory>\n"
                   "       d3d12_triangle_test --heap-switch <fixture directory>\n"
                   "       d3d12_triangle_test --separate-heap-switches <fixture directory>\n"
                   "       d3d12_triangle_test --batch-two-lists <fixture directory>\n"
                   "       d3d12_triangle_test --reverse-batch|--split-submits|--gated-submits|--queue-handoff <fixture directory>\n"
                   "       d3d12_triangle_test --sample-previous-target|--sample-across-queues|--sample-across-queues-clamp|--feedback-ping-pong <fixture directory>\n", stderr);
        return 1;
    }
    vktest::Device vk;
    const auto status = vk.initialize();
    if (status == vktest::DeviceStatus::unavailable) {
        std::puts("skip: Vulkan 1.3 with the required graphics device features is unavailable");
        return 77;
    }
    if (status != vktest::DeviceStatus::ready) return 1;
    VkPhysicalDeviceIDProperties id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
    VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
    vk.instance_fn<PFN_vkGetPhysicalDeviceProperties2>("vkGetPhysicalDeviceProperties2")(vk.physical, &properties);
    const auto& gpu = properties.properties;
    std::printf("Vulkan device: %s (vendor %04x, device %04x, driver 0x%08x, validation %s)\n",
                gpu.deviceName, gpu.vendorID, gpu.deviceID, gpu.driverVersion, vk.validation ? "on" : "off");
    if (!vk.bindless || gpu.limits.maxPushConstantsSize < 144) {
        std::puts("skip: bindless descriptor features and 144 push-constant bytes are required");
        return 77;
    }
    if (shader_lookup) return run_shader_lookup_test(vk, properties, id, argv[2]) ? 0 : 1;
    if (bptc) {
        if (!vk.bc || !vk.graphics_descriptor_tables || !vk.robust_buffer_access2) {
            std::puts("skip: BC texture sampling, root tables and robustBufferAccess2 are required");
            return 77;
        }
        return run_bptc_sampling(vk, properties, id, argv[2], argv + 3) ? 0 : 1;
    }
    if (indexed || quad) {
        if (!vk.robust_buffer_access2) {
            std::puts("skip: indexed POSITION0 fetch needs robustBufferAccess2 on this logical device");
            return 77;
        }
        if (quad) {
            if (!vk.graphics_descriptor_tables) {
                std::puts("skip: sampled root tables require shaderInt64 and bufferDeviceAddress");
                return 77;
            }
            return run_textured_quad(vk, properties, id, argv[2], *quad) ? 0 : 1;
        }
        return run_indexed_test(vk, properties, id, argv[2]) ? 0 : 1;
    }
    return run_test(vk, properties, id, argv[1], argv[2], use_vertex_buffer) ? 0 : 1;
}
