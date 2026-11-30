// Draw and read back a translated synthetic triangle through the Xbox D3D12 device proxy.
// The same commands with equivalent HLSL run on the matching native D3D12 adapter.
#include "vk_test_device.h"
#include "../shims/d3d12_com.h"
#include "../shims/d3d12_xs_device.h"

#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cwchar>
#include <filesystem>
#include <fstream>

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
)";

struct LookupShader {
    const wchar_t* filename;
    const char* entry;
    const char* profile;
};

constexpr LookupShader lookup_vertex_buffer{L"vs_vertex_buffer.dxbc", "vs_vertex_buffer", "vs_5_0"};
constexpr LookupShader lookup_rgba{L"ps_root_triangle.dxbc", "ps_main", "ps_5_0"};
constexpr std::array lookup_shaders{
    LookupShader{L"vs_root_triangle.dxbc", "vs_main", "vs_5_0"},
    lookup_rgba,
    LookupShader{L"ps_lookup_bgra.dxbc", "ps_bgra", "ps_5_0"},
    LookupShader{L"triangle_ps_unknown.dxbc", "ps_unindexed", "ps_5_0"},
    lookup_vertex_buffer,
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
    std::printf("Native D3D12 adapter matches Vulkan LUID (vendor %04x, device %04x)\n",
                desc.VendorId, desc.DeviceId);
    CHECK_HR(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
    return true;
}

bool create_proxy_device(const vktest::Device& vk, const VkPhysicalDeviceProperties& properties,
                         ComPtr<ID3D12Device>& device) {
    rt::d3d12::VulkanDeviceInfo info{};
    info.get_instance_proc = vk.instance_proc;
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
    ComPtr<ID3D12Device> inner;
    CHECK_HR(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&inner)));
    CHECK_HR(rt::d3d12_xs::create_device_proxy(inner.Get(), IID_PPV_ARGS(&device)));
    rt::d3d12::set_device_outer(inner.Detach(), device.Get());
    return true;
}

bool create_draw_pipeline(ID3D12Device* device, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps,
                          bool use_vertex_buffer, ComPtr<ID3D12RootSignature>& root,
                          ComPtr<ID3D12PipelineState>& pso, HRESULT expected_result = S_OK) {
    D3D12_ROOT_PARAMETER parameter{};
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameter.Constants = {0, 0, 4};
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const auto flags = use_vertex_buffer ? D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT
                                         : D3D12_ROOT_SIGNATURE_FLAG_NONE;
    const D3D12_ROOT_SIGNATURE_DESC root_desc{1, &parameter, 0, nullptr, flags};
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
    if (use_vertex_buffer) pso_desc.InputLayout = {&position, 1};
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
    pso_desc.RTVFormats[0] = format;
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
            DrawMode mode, Frames& pixels) {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    CHECK(create_draw_pipeline(device, vs, ps, mode != DrawMode::VertexId, root, pso));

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
                     DrawMode mode = DrawMode::VertexId) {
    std::printf("Drawing %s through shader lookup and native D3D12\n", label);
    Frames reference, translated;
    CHECK(render(native, vs, ps, false, mode, reference));
    CHECK(check_pixels("D3D12", reference, mode, expected_colors));
    CHECK(render(proxy, vs, ps, true, mode, translated));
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
    const bool indexed = argc == 3 && std::wcscmp(argv[1], L"--indexed") == 0;
    const bool use_vertex_buffer = argc == 4 && std::wcscmp(argv[3], L"--vertex-buffer") == 0;
    if (argc != 3 && !use_vertex_buffer) {
        std::fputs("usage: d3d12_triangle_test <translated VS.spv> <translated PS.spv> [--vertex-buffer]\n"
                   "       d3d12_triangle_test --emit-dxbc <fixture directory>\n"
                   "       d3d12_triangle_test --shader-lookup <fixture directory>\n"
                   "       d3d12_triangle_test --indexed <fixture directory>\n", stderr);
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
    if (indexed) {
        if (!vk.robust_buffer_access2) {
            std::puts("skip: indexed POSITION0 fetch needs robustBufferAccess2 on this logical device");
            return 77;
        }
        return run_indexed_test(vk, properties, id, argv[2]) ? 0 : 1;
    }
    return run_test(vk, properties, id, argv[1], argv[2], use_vertex_buffer) ? 0 : 1;
}
