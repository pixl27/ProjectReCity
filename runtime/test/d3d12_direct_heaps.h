// Included by the graphics test to share device selection, upload and readback helpers.
struct DirectHeapDraw {
    UINT resource_heap, sampler_heap, texture_slot, sampler_slot;
    UINT expected_texture, expected_x;
};

constexpr DirectHeapDraw direct_draws[]{
    {0, 0, 1, 1, 0, 0}, {0, 0, 2, 1, 1, 0}, {0, 0, 2, 2, 1, 1},
    {1, 0, 2, 2, 0, 1}, {1, 1, 2, 2, 0, 0}, {0, 0, 1, 1, 0, 0},
};

bool direct_pipeline(ID3D12Device* device, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps,
                     ComPtr<ID3D12RootSignature>& root, ComPtr<ID3D12PipelineState>& pipeline) {
    D3D12_ROOT_PARAMETER indices{};
    indices.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    indices.Constants = {0, 0, 2};
    indices.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const auto flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                       D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    D3D12_ROOT_SIGNATURE_DESC signature{1, &indices, 0, nullptr, flags};
    ComPtr<ID3DBlob> serialized;
    CHECK_HR(D3D12SerializeRootSignature(&signature, D3D_ROOT_SIGNATURE_VERSION_1_0, &serialized, nullptr));
    CHECK_HR(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                                         IID_PPV_ARGS(&root)));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = root.Get();
    desc.VS = vs;
    desc.PS = ps;
    desc.BlendState.RenderTarget[0] = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD,
        D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
    desc.SampleMask = UINT_MAX;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                        D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS};
    desc.DepthStencilState.BackFace = desc.DepthStencilState.FrontFace;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = format;
    desc.SampleDesc.Count = 1;
    CHECK_HR(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)));
    return true;
}

bool render_direct_heaps(ID3D12Device* device, bool xbox, D3D12_SHADER_BYTECODE vs,
                         D3D12_SHADER_BYTECODE ps, QuadFrames& frames) {
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12PipelineState> pso;
    CHECK(direct_pipeline(device, vs, ps, root, pso));
    copycmp::Run run;
    CHECK(run.init(device, xbox));
    QuadHeap views[2], samplers[2], rtv;
    CHECK(rtv.create(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, xbox));
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = desc.Height = 2;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Format = format;
    std::array<copycmp::Ptr<ID3D12Resource>, 2> textures, uploads;
    for (UINT texture = 0; texture < 2; ++texture) {
        CHECK(run.texture(desc, D3D12_RESOURCE_STATE_COPY_DEST, textures[texture]));
        CHECK(upload_quad_texture(run, desc, texture, textures[texture].p, uploads[texture]));
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = format;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2D.MipLevels = 1;
    for (UINT h = 0; h < 2; ++h) {
        CHECK(views[h].create(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, xbox));
        CHECK(samplers[h].create(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 3, xbox));
        for (UINT slot = 0; slot < 3; ++slot) {
            const UINT pattern = h ^ (slot == 1 ? 0u : 1u);
            device->CreateShaderResourceView(textures[pattern].p, &srv, views[h].cpu_slot(slot));
            D3D12_SAMPLER_DESC sampler{};
            sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = pattern
                ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP : D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            sampler.MaxAnisotropy = 1;
            sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            device->CreateSampler(&sampler, samplers[h].cpu_slot(slot));
        }
    }
    desc.Width = width;
    desc.Height = height;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    copycmp::Ptr<ID3D12Resource> target;
    CHECK(run.texture(desc, D3D12_RESOURCE_STATE_RENDER_TARGET, target));
    device->CreateRenderTargetView(target.p, nullptr, rtv.cpu);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT foot{};
    UINT64 bytes = 0;
    CHECK(quad_footprint(device, desc, foot, bytes));
    std::array<copycmp::Ptr<ID3D12Resource>, std::size(direct_draws)> buffers;
    const D3D12_VIEWPORT viewport{0, 0, float(width), float(height), 0, 1};
    const D3D12_RECT scissor{0, 0, width, height};
    const auto clear = unorm(background);
    auto* list = run.list.p;
    list->SetPipelineState(pso.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(1, &rtv.cpu, FALSE, nullptr);
    for (UINT frame = 0; frame < std::size(direct_draws); ++frame) {
        const auto& draw = direct_draws[frame];
        CHECK(run.buffer(D3D12_HEAP_TYPE_READBACK, bytes, D3D12_RESOURCE_STATE_COPY_DEST, buffers[frame]));
        if (frame)
            copycmp::transition(list, target.p, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!frame || direct_draws[frame - 1].resource_heap != draw.resource_heap ||
            direct_draws[frame - 1].sampler_heap != draw.sampler_heap) {
            ID3D12DescriptorHeap* bound[]{views[draw.resource_heap].heap.Get(), samplers[draw.sampler_heap].heap.Get()};
            list->SetDescriptorHeaps(2, bound);
            list->SetGraphicsRootSignature(root.Get());
        }
        list->ClearRenderTargetView(rtv.cpu, clear.data(), 0, nullptr);
        const UINT slots[]{draw.texture_slot, draw.sampler_slot};
        list->SetGraphicsRoot32BitConstants(0, 2, slots, 0);
        list->DrawInstanced(3, 1, 0, 0);
        copycmp::transition(list, target.p, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        const auto src = copycmp::sub_loc(target.p, 0), dst = copycmp::foot_loc(buffers[frame].p, foot);
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    const auto error = run.submit();
    if (!error.empty()) std::fprintf(stderr, "Direct heap submission: %s\n", error.c_str());
    CHECK(error.empty());
    for (const auto& buffer : buffers) CHECK(read_quad_pixels(buffer.p, foot, bytes, frames.emplace_back()));
    return true;
}

bool compare_direct_heaps(ID3D12Device* native, const vktest::Device& vk, const VkPhysicalDeviceProperties& props,
                          const std::filesystem::path& dir) {
    std::vector<std::uint32_t> native_vs, native_ps, vs_words, ps_words;
    CHECK(read_words((dir / "vs_direct_heaps.dxil").c_str(), native_vs));
    CHECK(read_words((dir / "ps_direct_heaps.dxil").c_str(), native_ps));
    CHECK(read_words((dir / "spirv/vs_root_triangle.spv").c_str(), vs_words));
    CHECK(read_words((dir / "spirv/ps_direct_heaps.spv").c_str(), ps_words));
    const auto vs = rt::d3d12::translated_shader_blob(vs_words, VK_SHADER_STAGE_VERTEX_BIT);
    const auto ps = rt::d3d12::translated_shader_blob(ps_words, VK_SHADER_STAGE_FRAGMENT_BIT, 3);
    const auto code = [](const auto& words) { return D3D12_SHADER_BYTECODE{words.data(), words.size() * sizeof(words[0])}; };
    QuadFrames reference, translated;
    CHECK(render_direct_heaps(native, false, code(native_vs), code(native_ps), reference));
    ComPtr<ID3D12Device> proxy;
    CHECK(create_proxy_device(vk, props, proxy));
    CHECK(render_direct_heaps(proxy.Get(), true, code(vs), code(ps), translated));
    CHECK(vk.validation_errors() == 0);
    for (UINT i = 0; i < std::size(direct_draws); ++i) {
        const auto& draw = direct_draws[i];
        const Color foreground = quad_texel(draw.expected_texture, draw.expected_x, 0);
        for (UINT y = 0; y < height; ++y) for (UINT x = 0; x < width; ++x) {
            const auto actual = reference[i][y * width + x];
            const bool interior = x >= 16 && y >= 16 && x + y < 63;
            const bool edge = x >= 16 && y >= 16 && x + y == 63;
            CHECK(actual == (interior ? foreground : background) || (edge && actual == foreground));
        }
        CHECK(compare_frame(translated[i], reference[i], i, "native SM 6.6"));
        std::printf("Draw %u, resource heap %u slot %u, sampler heap %u slot %u: %u pixels match, RGBA ",
                    i + 1, draw.resource_heap, draw.texture_slot, draw.sampler_heap, draw.sampler_slot, width * height);
        print_color(stdout, foreground);
        std::puts("");
    }
    return true;
}

int run_direct_heaps(const vktest::Device& vk, const VkPhysicalDeviceProperties2& props,
                     const VkPhysicalDeviceIDProperties& id, const wchar_t* assets) {
    ComPtr<ID3D12Device> native;
    if (!create_native_device(id, native)) return 1;
    D3D12_FEATURE_DATA_SHADER_MODEL sm{D3D_SHADER_MODEL_6_6};
    D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
    if (!vk.graphics_descriptor_tables || FAILED(native->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) ||
        sm.HighestShaderModel < D3D_SHADER_MODEL_6_6 ||
        FAILED(native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) ||
        options.ResourceBindingTier < D3D12_RESOURCE_BINDING_TIER_3) {
        std::puts("skip: direct indexing requires native SM 6.6 / resource binding tier 3 and Vulkan descriptor support");
        return 77;
    }
    return compare_direct_heaps(native.Get(), vk, props.properties, assets) ? 0 : 1;
}
