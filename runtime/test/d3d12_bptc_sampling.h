// Fixed-size fixtures produced by tests/run_bptc_gpu_sampling.py. A float target
// retains BC6H sign and HDR range, and the linearized BC7 sRGB output.
using FloatTexel = std::array<float, 4>;
using BptcBlocks = std::array<std::uint8_t, 48>;
constexpr auto bptc_target = DXGI_FORMAT_R32G32B32A32_FLOAT;

bool read_bptc_dds(const wchar_t* path, DXGI_FORMAT dxgi, BptcBlocks& blocks) {
    std::ifstream file(std::filesystem::path(path), std::ios::binary);
    std::array<std::uint32_t, 37> header{};
    CHECK(file.read(reinterpret_cast<char*>(header.data()), sizeof(header)));
    CHECK(header[0] == 0x20534444 && header[1] == 124 && header[3] == 8 && header[4] == 4);
    CHECK(header[7] == 2 && header[19] == 32 && header[21] == 0x30315844);
    CHECK(header[32] == static_cast<std::uint32_t>(dxgi) && header[33] == 3 && header[35] == 1);
    CHECK(file.read(reinterpret_cast<char*>(blocks.data()), blocks.size()));
    CHECK(file.peek() == std::ifstream::traits_type::eof());
    return true;
}

bool draw_bptc_mip(ID3D12Device* device, bool proxy, ID3D12RootSignature* root,
                   ID3D12PipelineState* pso, DXGI_FORMAT dxgi, const BptcBlocks& blocks,
                   UINT mip, std::vector<FloatTexel>& pixels) {
    copycmp::Run run;
    CHECK(run.init(device, proxy));
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = 4;
    desc.Height = 8;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 2;
    desc.Format = dxgi;
    desc.SampleDesc.Count = 1;
    copycmp::Ptr<ID3D12Resource> texture, upload, target, readback, vb;
    CHECK(run.texture(desc, D3D12_RESOURCE_STATE_COPY_DEST, texture));
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> footprints{};
    std::array<UINT, 2> rows{};
    std::array<UINT64, 2> row_bytes{};
    UINT64 size{};
    device->GetCopyableFootprints(&desc, 0, 2, 0, footprints.data(), rows.data(), row_bytes.data(), &size);
    CHECK(size && size < 4096);
    std::vector<std::uint8_t> padded(static_cast<size_t>(size));
    size_t consumed = 0;
    for (UINT level = 0; level < 2; ++level) {
        const auto& foot = footprints[level];
        CHECK(rows[level] == (level ? 1u : 2u) && row_bytes[level] == 16);
        for (UINT row = 0; row < rows[level]; ++row) {
            const UINT64 offset = foot.Offset + row * UINT64(foot.Footprint.RowPitch);
            CHECK(offset + 16 <= size && consumed + 16 <= blocks.size());
            std::memcpy(padded.data() + offset, blocks.data() + consumed, 16);
            consumed += 16;
        }
    }
    CHECK(quad_upload(run, padded.data(), padded.size(), upload));
    for (UINT level = 0; level < 2; ++level) {
        const auto src = copycmp::foot_loc(upload.p, footprints[level]);
        const auto dst = copycmp::sub_loc(texture.p, level);
        run.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    run.barrier(texture.p, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    QuadHeap views, samplers, rtv;
    CHECK(views.create(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, proxy));
    CHECK(samplers.create(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, proxy));
    CHECK(rtv.create(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, proxy));
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = dxgi;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = desc.MipLevels;
    device->CreateShaderResourceView(texture.p, &srv, views.cpu);
    D3D12_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MinLOD = sampler.MaxLOD = static_cast<float>(mip);
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    device->CreateSampler(&sampler, samplers.cpu);

    const UINT w = 4 >> mip, h = 8 >> mip;
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.Format = bptc_target;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    CHECK(run.texture(desc, D3D12_RESOURCE_STATE_RENDER_TARGET, target));
    device->CreateRenderTargetView(target.p, nullptr, rtv.cpu);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT read_foot{};
    UINT read_rows{};
    UINT64 read_bytes{};
    device->GetCopyableFootprints(&desc, 0, 1, 0, &read_foot, &read_rows, &read_bytes, &size);
    CHECK(read_rows == h && read_bytes == w * sizeof(FloatTexel) && size < 4096);
    CHECK(read_foot.Offset + (h - 1) * UINT64(read_foot.Footprint.RowPitch) + read_bytes <= size);
    CHECK(run.buffer(D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_STATE_COPY_DEST, readback));
    constexpr float quad_vertices[][4] = {
        {-1, 1, 0, 0}, {1, 1, 1, 0}, {-1,-1, 0, 1},
        {-1,-1, 0, 1}, {1, 1, 1, 0}, { 1,-1, 1, 1},
    };
    CHECK(quad_upload(run, quad_vertices, sizeof(quad_vertices), vb));
    const D3D12_VERTEX_BUFFER_VIEW view{vb->GetGPUVirtualAddress(), sizeof(quad_vertices), sizeof(quad_vertices[0])};
    const D3D12_VIEWPORT viewport{0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
    const D3D12_RECT scissor{0, 0, LONG(w), LONG(h)};
    const FloatTexel sentinel{-1, -1, -1, -1};
    ID3D12DescriptorHeap* heaps[]{views.heap.Get(), samplers.heap.Get()};
    run.list->SetGraphicsRootSignature(root);
    run.list->SetPipelineState(pso);
    run.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    run.list->IASetVertexBuffers(0, 1, &view);
    run.list->RSSetViewports(1, &viewport);
    run.list->RSSetScissorRects(1, &scissor);
    run.list->OMSetRenderTargets(1, &rtv.cpu, FALSE, nullptr);
    run.list->ClearRenderTargetView(rtv.cpu, sentinel.data(), 0, nullptr);
    run.list->SetDescriptorHeaps(2, heaps);
    run.list->SetGraphicsRootDescriptorTable(0, views.gpu);
    run.list->SetGraphicsRootDescriptorTable(1, samplers.gpu);
    run.list->DrawInstanced(6, 1, 0, 0);
    run.barrier(target.p, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    const auto src = copycmp::sub_loc(target.p, 0);
    const auto dst = copycmp::foot_loc(readback.p, read_foot);
    run.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    const auto error = run.submit();
    if (!error.empty()) std::fprintf(stderr, "%s\n", error.c_str());
    CHECK(error.empty());
    void* mapped{};
    const D3D12_RANGE readable{0, SIZE_T(size)}, no_write{};
    CHECK_HR(readback->Map(0, &readable, &mapped));
    pixels.resize(w * h);
    for (UINT y = 0; y < h; ++y)
        std::memcpy(pixels.data() + y * w, static_cast<const std::uint8_t*>(mapped) +
                    read_foot.Offset + y * read_foot.Footprint.RowPitch, size_t(read_bytes));
    readback->Unmap(0, &no_write);
    return true;
}

bool run_bptc_sampling(const vktest::Device& vk, const VkPhysicalDeviceProperties2& properties,
                       const VkPhysicalDeviceIDProperties& id, const wchar_t* directory, wchar_t** paths) {
    ComPtr<ID3D12Device> host, proxy;
    CHECK(create_native_device(id, host));
    CHECK(create_proxy_device(vk, properties.properties, proxy));
    ComPtr<ID3DBlob> vs_blob, ps_blob;
    D3D12_SHADER_BYTECODE vs{}, ps{};
    CHECK(read_lookup_bytecode(directory, lookup_uv_vs, vs_blob, vs));
    CHECK(read_lookup_bytecode(directory, lookup_quad_ps, ps_blob, ps));
    const D3D12_INPUT_ELEMENT_DESC layout[]{
        {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };
    ComPtr<ID3D12RootSignature> roots[2];
    ComPtr<ID3D12PipelineState> pipelines[2];
    ID3D12Device* devices[]{host.Get(), proxy.Get()};
    for (UINT api = 0; api < 2; ++api)
        CHECK(create_draw_pipeline(devices[api], vs, ps, true, roots[api], pipelines[api],
                                   S_OK, RootLayout::Tables, layout, bptc_target));
    const DXGI_FORMAT formats[]{DXGI_FORMAT_BC6H_UF16, DXGI_FORMAT_BC6H_SF16,
                                DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_UNORM_SRGB};
    std::array<std::vector<FloatTexel>, 2> linear_bc7;
    for (size_t i = 0; i < std::size(formats); ++i) {
        BptcBlocks blocks;
        CHECK(read_bptc_dds(paths[i], formats[i], blocks));
        bool negative = false, hdr = false;
        for (UINT mip = 0; mip < 2; ++mip) {
            std::vector<FloatTexel> native, translated;
            CHECK(draw_bptc_mip(host.Get(), false, roots[0].Get(), pipelines[0].Get(), formats[i], blocks, mip, native));
            CHECK(draw_bptc_mip(proxy.Get(), true, roots[1].Get(), pipelines[1].Get(), formats[i], blocks, mip, translated));
            CHECK(native.size() == translated.size());
            float low = native[0][0], high = low;
            bool srgb_changes_rgb = false;
            for (size_t p = 0; p < native.size(); ++p) {
                if (std::memcmp(&native[p], &translated[p], sizeof(FloatTexel))) {
                    std::fprintf(stderr, "DXGI %u mip %u pixel %zu: native [%g %g %g %g], proxy [%g %g %g %g]\n",
                        formats[i], mip, p, native[p][0], native[p][1], native[p][2], native[p][3],
                        translated[p][0], translated[p][1], translated[p][2], translated[p][3]);
                    return false;
                }
                CHECK(native[p][3] >= 0 && native[p][3] <= 1);
                if (i < 2) CHECK(native[p][3] == 1);
                for (UINT c = 0; c < 3; ++c) {
                    CHECK(std::isfinite(native[p][c]));
                    low = std::min(low, native[p][c]);
                    high = std::max(high, native[p][c]);
                    if (i == 3) {
                        CHECK(native[p][3] == linear_bc7[mip][p][3]);
                        CHECK(native[p][c] <= linear_bc7[mip][p][c]);
                        srgb_changes_rgb |= native[p][c] < linear_bc7[mip][p][c];
                    }
                }
            }
            CHECK(high > low);
            if (i == 0) CHECK(low >= 0);
            negative |= low < 0;
            hdr |= high > 1;
            if (i == 2) linear_bc7[mip] = native;
            if (i == 3) CHECK(srgb_changes_rgb);
            std::printf("DXGI %u mip %u (%ux%u): %zu RGBA32F pixels bit-identical, RGB range [%g, %g]\n",
                        formats[i], mip, 4u >> mip, 8u >> mip, native.size(), low, high);
        }
        if (i < 2) CHECK(hdr);
        if (i == 1) CHECK(negative);
    }
    for (auto& pso : pipelines) pso.Reset();
    for (auto& root : roots) root.Reset();
    proxy.Reset();
    std::printf("Vulkan validation errors: %u (%s)\n", vk.validation_errors(), vk.validation ? "on" : "off");
    CHECK(vk.validation_errors() == 0);
    return true;
}
