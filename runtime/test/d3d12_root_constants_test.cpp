#include "vk_test_device.h"
#include "../shims/d3d12_com.h"
#include "../shims/d3d12_xs_device.h"

#include <wrl/client.h>

using Microsoft::WRL::ComPtr;

#define EXPECT(condition) do { \
    if (!(condition)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); return 1; } \
} while (0)

int main() {
    vktest::Device d;
    const auto status = d.initialize();
    if (status == vktest::DeviceStatus::unavailable) {
        std::puts("skip: Vulkan 1.3 with the required graphics device features is unavailable");
        return 77;
    }
    EXPECT(status == vktest::DeviceStatus::ready);
    VkPhysicalDeviceProperties properties{};
    d.instance_fn<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties")(d.physical, &properties);
    const auto push_bytes = properties.limits.maxPushConstantsSize;
    std::printf("Vulkan device: %s, maxPushConstantsSize=%u\n", properties.deviceName, push_bytes);
    if (!d.bindless || push_bytes < 144) {
        std::puts("skip: the selected GPU requires bindless descriptor features and 144 push-constant bytes");
        return 77;
    }

    D3D12_ROOT_PARAMETER constants{};
    constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.Constants.Num32BitValues = 1;
    constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = 1;
    desc.pParameters = &constants;
    ComPtr<ID3DBlob> blob;
    EXPECT(SUCCEEDED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, nullptr)));
    EXPECT(blob && blob->GetBufferSize() > 4);

    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 1;
    D3D12_ROOT_PARAMETER table{};
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable = {1, &range};
    table.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    desc.pParameters = &table;
    ComPtr<ID3DBlob> table_blob;
    EXPECT(SUCCEEDED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &table_blob, nullptr)));
    EXPECT(table_blob);

    rt::d3d12::VulkanDeviceInfo info{};
    info.get_instance_proc = d.instance_proc;
    info.instance = d.instance;
    info.physical = d.physical;
    info.device = d.device;
    info.queue = d.queue;
    info.queue_family = d.family;
    info.max_push_constants_size = push_bytes;
    info.bindless = d.bindless;
    info.bindless_partially_bound = d.partially_bound;
    info.graphics_descriptor_tables = d.graphics_descriptor_tables;
    info.texture_compression_bc = d.bc;
    ComPtr<ID3D12Device> inner;
    EXPECT(rt::d3d12::create_vulkan_device(info, IID_PPV_ARGS(&inner)) == S_OK && inner);
    ComPtr<ID3D12Device> device;
    EXPECT(rt::d3d12_xs::create_device_proxy(inner.Get(), IID_PPV_ARGS(&device)) == S_OK && device);
    // The proxy now owns the inner reference. Its children must return the Xbox-facing device.
    rt::d3d12::set_device_outer(inner.Detach(), device.Get());

    ComPtr<ID3D12RootSignature> root;
    EXPECT(device->CreateRootSignature(0, blob->GetBufferPointer(), 4, IID_PPV_ARGS(&root)) == E_INVALIDARG);
    EXPECT(!root);
    const HRESULT table_result = device->CreateRootSignature(0, table_blob->GetBufferPointer(),
                                                              table_blob->GetBufferSize(), IID_PPV_ARGS(&root));
    if (d.graphics_descriptor_tables) {
        EXPECT(table_result == S_OK && root);
        EXPECT(rt::d3d12::root_signature_pipeline_layout(root.Get()) != VK_NULL_HANDLE);
        root.Reset();
    } else {
        EXPECT(table_result == E_NOTIMPL && !root);
    }

    const HRESULT result = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                        IID_PPV_ARGS(&root));
    if (FAILED(result))
        std::fprintf(stderr, "CreateRootSignature returned 0x%08lX\n", static_cast<unsigned long>(result));
    EXPECT(result == S_OK && root);
    const VkPipelineLayout layout = rt::d3d12::root_signature_pipeline_layout(root.Get());
    EXPECT(layout != VK_NULL_HANDLE);

    D3D12_ROOT_PARAMETER1 constants11{};
    constants11.ParameterType = constants.ParameterType;
    constants11.Constants = constants.Constants;
    constants11.ShaderVisibility = constants.ShaderVisibility;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC desc11{};
    desc11.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    desc11.Desc_1_1.NumParameters = 1;
    desc11.Desc_1_1.pParameters = &constants11;
    ComPtr<ID3DBlob> blob11;
    EXPECT(SUCCEEDED(D3D12SerializeVersionedRootSignature(&desc11, &blob11, nullptr)));
    EXPECT(blob11);
    ComPtr<ID3D12RootSignature> root11;
    EXPECT(device->CreateRootSignature(0, blob11->GetBufferPointer(), blob11->GetBufferSize(),
                                        IID_PPV_ARGS(&root11)) == S_OK);
    EXPECT(root11);
    EXPECT(rt::d3d12::root_signature_pipeline_layout(root11.Get()) != VK_NULL_HANDLE);
    root11.Reset();

    ComPtr<IUnknown> root_identity;
    EXPECT(root->QueryInterface(IID_PPV_ARGS(&root_identity)) == S_OK);
    ComPtr<ID3D12RootSignature> round_trip;
    EXPECT(root_identity.As(&round_trip) == S_OK && round_trip.Get() == root.Get());
    root_identity.Reset();
    round_trip.Reset();

    ComPtr<IUnknown> device_identity;
    EXPECT(device.As(&device_identity) == S_OK);
    IUnknown* const expected_owner = device_identity.Get();
    device_identity.Reset();
    device.Reset();
    // The signature must keep its parent alive after the caller releases the device.
    EXPECT(root->GetDevice(IID_PPV_ARGS(&device_identity)) == S_OK);
    EXPECT(device_identity.Get() == expected_owner);
    device_identity.Reset();
    EXPECT(rt::d3d12::root_signature_pipeline_layout(root.Get()) == layout);

    const auto push_constants = d.fn<PFN_vkCmdPushConstants>("vkCmdPushConstants");
    EXPECT(push_constants);
    EXPECT(d.run([&](VkCommandBuffer commands) {
        const std::uint32_t value = 0x12345678;
        push_constants(commands, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(value), &value);
        return true;
    }));
    std::puts("vkCmdPushConstants submission completed");
    root.Reset();
    EXPECT(d.validation_errors() == 0);
    std::printf("Vulkan root signatures passed (native DXBC v1.0: %zu bytes)\n", blob->GetBufferSize());
    return 0;
}
