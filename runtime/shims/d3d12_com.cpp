#include "d3d12_com.h"

#include "d3d12_stubs.h"  // generated
#include "d3d12_com_object.h"
#include "d3d12_trace.h"
#include "../src/gfx10_descriptors.h"

#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <set>
#include <source_location>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace rt::d3d12 {

void stub(const char* method) {
    // Generated API stubs pass a bare method name; explanatory diagnostics are not separate calls.
    if (!std::strchr(method, '(')) d3d12_trace::record(method, "unsupported");
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(method).second) std::fprintf(stderr, "[rt] d3d12: unimplemented %s\n", method);
}

namespace {

// Reports a deliberate simplification once (unlike stub, which reports a method not implemented).
void note_once(const char* what) {
    static std::mutex mutex;
    static std::set<std::string> seen;
    std::lock_guard lock(mutex);
    if (seen.insert(what).second) std::fprintf(stderr, "[rt] d3d12: %s\n", what);
}

const char* name(recity::ReplayResult result) {
    switch (result) {
    case recity::ReplayResult::success: return "success";
    case recity::ReplayResult::list_open: return "a list is not closed";
    case recity::ReplayResult::unresolved_resource: return "unknown resource";
    case recity::ReplayResult::invalid_subresource: return "invalid subresource";
    case recity::ReplayResult::invalid_clear: return "invalid clear";
    case recity::ReplayResult::invalid_copy: return "invalid copy or resolve";
    case recity::ReplayResult::invalid_query: return "invalid query";
    case recity::ReplayResult::unsupported: return "unsupported";
    }
    return "?";
}

class CommandAllocator final
    : public Child<CommandAllocator, ID3D12CommandAllocatorStubs, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable,
                    ID3D12CommandAllocator> {
public:
    // {7d0e6b51-34a2-4f0c-9a61-0c5b2e8f4a10}
    static constexpr GUID kTag{0x7d0e6b51, 0x34a2, 0x4f0c, {0x9a, 0x61, 0x0c, 0x5b, 0x2e, 0x8f, 0x4a, 0x10}};
    explicit CommandAllocator(D3D12_COMMAND_LIST_TYPE type) : type_(type) {}
    // Lists own their recorded commands, so there is nothing to free. D3D12 forbids resetting an allocator whose
    // lists are still executing; that is the application's job, as on D3D12.
    HRESULT STDMETHODCALLTYPE Reset() override { return S_OK; }
    D3D12_COMMAND_LIST_TYPE type() const { return type_; }
    static CommandAllocator* from(IUnknown* object) { return Child::from<CommandAllocator>(object); }

private:
    D3D12_COMMAND_LIST_TYPE type_;
};

class GraphicsCommandList final
    : public Child<GraphicsCommandList, ID3D12GraphicsCommandList8Stubs, ID3D12Object, ID3D12DeviceChild,
                    ID3D12CommandList, ID3D12GraphicsCommandList, ID3D12GraphicsCommandList1,
                    ID3D12GraphicsCommandList2, ID3D12GraphicsCommandList3, ID3D12GraphicsCommandList4,
                    ID3D12GraphicsCommandList5, ID3D12GraphicsCommandList6, ID3D12GraphicsCommandList7,
                    ID3D12GraphicsCommandList8> {
public:
    // {2f8a7c33-91d4-4b6e-8e05-6d3f1a9b2c47}
    static constexpr GUID kTag{0x2f8a7c33, 0x91d4, 0x4b6e, {0x8e, 0x05, 0x6d, 0x3f, 0x1a, 0x9b, 0x2c, 0x47}};
    GraphicsCommandList(D3D12_COMMAND_LIST_TYPE type, IUnknown* device) : type_(type), owner_(device) {}
    bool has_invalid_graphics() const { return invalid_graphics_; }

    void STDMETHODCALLTYPE SetGraphicsRootSignature(ID3D12RootSignature* root) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::SetGraphicsRootSignature");
        if (!graphics_recording() || (root && !root_signature_pipeline_layout(root))) return check_graphics(false);
        if (root_.get() != root) {
            root_ = retain(root);
            constants_.clear();
            tables_set_ = 0;
        }
    }

    void STDMETHODCALLTYPE SetDescriptorHeaps(UINT count, ID3D12DescriptorHeap* const* heaps) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::SetDescriptorHeaps");
        if (!graphics_recording() || count > heaps_.size() || (count && !heaps)) return check_graphics(false);
        decltype(heaps_) next{};
        decltype(heap_bindings_) bindings{};
        for (UINT i = 0; i < count; ++i) {
            GraphicsDescriptorHeap binding{};
            if (!graphics_descriptor_heap(heaps[i], owner_, binding) || UINT(binding.type) >= next.size() ||
                next[binding.type]) return check_graphics(false);
            next[binding.type] = retain(heaps[i]);
            bindings[binding.type] = binding;
        }
        if (next != heaps_) tables_set_ = 0;
        heaps_ = std::move(next);
        heap_bindings_ = bindings;
    }

    void STDMETHODCALLTYPE SetGraphicsRootDescriptorTable(UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::SetGraphicsRootDescriptorTable");
        GraphicsRootTable table{};
        if (!graphics_recording() || !graphics_root_table(root_.get(), index, table)) return check_graphics(false);
        const auto& heap = heap_bindings_[table.heap_type];
        if (!heap.start || handle.ptr < heap.start) return check_graphics(false);
        const UINT64 offset = handle.ptr - heap.start;
        if (offset % kDescriptorSize || offset >= heap.size ||
            UINT64(table.descriptors) * kDescriptorSize > heap.size - offset) return check_graphics(false);
        if (constants_.size() < table.first_word + 2) constants_.resize(table.first_word + 2);
        constants_[table.first_word] = UINT(handle.ptr);
        constants_[table.first_word + 1] = UINT(handle.ptr >> 32);
        tables_set_ |= 1u << index;
    }

    void STDMETHODCALLTYPE SetGraphicsRoot32BitConstant(UINT index, UINT value, UINT offset) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstant");
        set_constants(index, 1, &value, offset);
    }
    void STDMETHODCALLTYPE SetGraphicsRoot32BitConstants(UINT index, UINT count, const void* values, UINT offset) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::SetGraphicsRoot32BitConstants");
        set_constants(index, count, values, offset);
    }
    void STDMETHODCALLTYPE SetPipelineState(ID3D12PipelineState* state) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::SetPipelineState");
        check_graphics(bind_pipeline(state));
    }
    bool bind_pipeline(ID3D12PipelineState* state) {
        if (!graphics_recording() || !graphics_pipeline_binding(state, owner_, pipeline_, pipeline_root_,
                                                          vertex_fetch_bytes_, robust_vertex_fetch_, tables_required_, direct_heaps_))
            return false;
        pipeline_owner_ = retain(state);
        return true;
    }
    void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY topology) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::IASetPrimitiveTopology");
        if (!graphics_recording()) return check_graphics(false);
        topology_ = topology;
    }
    void STDMETHODCALLTYPE RSSetViewports(UINT count, const D3D12_VIEWPORT* viewports) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::RSSetViewports");
        if (!graphics_recording() || count > 1 || (count && !viewports)) return check_graphics(false);
        viewport_set_ = count != 0;
        if (!count) return;
        const auto& v = *viewports;
        viewport_ = {v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth};
        check_graphics(std::all_of(viewport_.begin(), viewport_.end(), [](float n) { return std::isfinite(n); }) &&
              v.Width >= 0 && v.Height >= 0 && v.MinDepth >= 0 && v.MinDepth <= 1 && v.MaxDepth >= 0 && v.MaxDepth <= 1);
    }
    void STDMETHODCALLTYPE RSSetScissorRects(UINT count, const D3D12_RECT* rects) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::RSSetScissorRects");
        if (!graphics_recording() || count > 1 || (count && !rects)) return check_graphics(false);
        scissor_set_ = count != 0;
        if (count) {
            scissor_ = {rects->left, rects->top, rects->right, rects->bottom};
            check_graphics(scissor_.left <= scissor_.right && scissor_.top <= scissor_.bottom);
        }
    }
    void STDMETHODCALLTYPE OMSetRenderTargets(UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* targets,
                                             BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE* depth) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::OMSetRenderTargets");
        if (!graphics_recording() || depth || count > 1 || (count && (!targets || !targets->ptr))) return check_graphics(false);
        target_ = count ? *reinterpret_cast<const recity::TargetView*>(targets->ptr) : recity::TargetView{};
        check_graphics(!count || target_.resource != 0);
    }
    void STDMETHODCALLTYPE IASetVertexBuffers(UINT slot, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::IASetVertexBuffers");
        if (!graphics_recording()) return check_graphics(false);
        if (!count) return;
        if (slot != 0 || count != 1) return check_graphics(false);
        vertex_buffer_ = views ? recity::VertexBufferView{views->BufferLocation, views->SizeInBytes, views->StrideInBytes}
                               : recity::VertexBufferView{};
    }
    void STDMETHODCALLTYPE IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW* view) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::IASetIndexBuffer");
        if (!graphics_recording()) return check_graphics(false);
        if (!view) {
            index_buffer_ = {};
            return;
        }
        UINT index_size;
        switch (view->Format) {
        case DXGI_FORMAT_R16_UINT: index_size = 2; break;
        case DXGI_FORMAT_R32_UINT: index_size = 4; break;
        default: return check_graphics(false);
        }
        index_buffer_ = {view->BufferLocation, view->SizeInBytes, index_size};
    }
    void STDMETHODCALLTYPE DrawInstanced(UINT vertices, UINT instances, UINT first_vertex, UINT first_instance) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::DrawInstanced");
        record_draw(vertices, instances, first_vertex, first_instance, std::nullopt);
    }
    void STDMETHODCALLTYPE DrawIndexedInstanced(UINT count, UINT instances, UINT first_index, INT base_vertex,
                                               UINT first_instance) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::DrawIndexedInstanced");
        record_draw(0, instances, 0, first_instance, recity::IndexedDraw{index_buffer_, count, first_index, base_vertex});
    }

    const recity::CommandList& commands() const { return list_; }
    UINT front_stencil_ref() const { return front_stencil_ref_; }
    UINT back_stencil_ref() const { return back_stencil_ref_; }

    D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE GetType() override {
        d3d12_trace::record("ID3D12CommandList::GetType");
        return type_;
    }
    D3D12_COMMAND_LIST_TYPE type() const { return type_; }

    // E_INVALIDARG when a call during recording was invalid, or a query was begun and not ended, as D3D12's Close
    // reports it.
    HRESULT STDMETHODCALLTYPE Close() override {
        constexpr auto method = "ID3D12GraphicsCommandList::Close";
        if (list_.queries_open()) invalid_ = true;
        if (!list_.close()) return d3d12_trace::result(method, E_FAIL);
        return d3d12_trace::result(method, invalid_ ? E_INVALIDARG : S_OK);
    }

    HRESULT STDMETHODCALLTYPE Reset(ID3D12CommandAllocator* allocator, ID3D12PipelineState* state) override {
        constexpr auto method = "ID3D12GraphicsCommandList::Reset";
        CommandAllocator* command_allocator = CommandAllocator::from(allocator);
        if (!command_allocator || command_allocator->type() != type_)
            return d3d12_trace::result(method, E_INVALIDARG);
        if (!list_.reset()) return d3d12_trace::result(method, E_FAIL);  // D3D12 resets only closed lists
        invalid_ = false;
        invalid_graphics_ = false;
        front_stencil_ref_ = back_stencil_ref_ = 0;  // Reset returns every list state to its default
        stencil_ref_set_ = false;
        root_.reset();
        constants_.clear();
        heaps_ = {};
        heap_bindings_ = {};
        tables_required_ = tables_set_ = direct_heaps_ = 0;
        pipeline_owner_.reset();
        vertex_buffer_ = {};
        index_buffer_ = {};
        vertex_fetch_bytes_ = 0;
        robust_vertex_fetch_ = false;
        pipeline_root_ = nullptr;
        pipeline_ = VK_NULL_HANDLE;
        viewport_set_ = scissor_set_ = false;
        target_ = {};
        topology_ = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        if (state && !bind_pipeline(state)) {
            check_graphics(false);
            return d3d12_trace::result(method, E_INVALIDARG);
        }
        return d3d12_trace::result(method, S_OK);
    }

    void STDMETHODCALLTYPE ExecuteBundle(ID3D12GraphicsCommandList* command_list) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::ExecuteBundle");
        if (type_ != D3D12_COMMAND_LIST_TYPE_DIRECT) return check(false);
        GraphicsCommandList* bundle = from(command_list);
        if (!bundle || bundle->type_ != D3D12_COMMAND_LIST_TYPE_BUNDLE || bundle->invalid_ ||
            !bundle->list_.closed())
            return check(false);
        if (!list_.execute_bundle(bundle->list_)) return check(false);

        // Only the sticky state currently recorded by this COM layer is carried back from the bundle.
        if (bundle->stencil_ref_set_) {
            front_stencil_ref_ = bundle->front_stencil_ref_;
            back_stencil_ref_ = bundle->back_stencil_ref_;
            stencil_ref_set_ = true;
        }
    }

    void STDMETHODCALLTYPE ResourceBarrier(UINT count, const D3D12_RESOURCE_BARRIER* barriers) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::ResourceBarrier");
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        for (UINT i = 0; i < count; ++i) {
            const auto& b = barriers[i];
            switch (b.Type) {
            case D3D12_RESOURCE_BARRIER_TYPE_TRANSITION:
                check(list_.transition({resource_id(b.Transition.pResource), b.Transition.Subresource,
                                        static_cast<std::uint32_t>(b.Transition.StateBefore),
                                        static_cast<std::uint32_t>(b.Transition.StateAfter)},
                                       static_cast<std::uint32_t>(b.Flags)));
                break;
            case D3D12_RESOURCE_BARRIER_TYPE_ALIASING:
                check(!b.Flags && list_.aliasing_barrier({resource_id(b.Aliasing.pResourceBefore),
                                                          resource_id(b.Aliasing.pResourceAfter)}));
                break;
            case D3D12_RESOURCE_BARRIER_TYPE_UAV:
                check(!b.Flags && list_.uav_barrier({resource_id(b.UAV.pResource)}));
                break;
            default:
                check(false);
            }
        }
    }

    void STDMETHODCALLTYPE Barrier(UINT32 groups, const D3D12_BARRIER_GROUP* group) override {
        d3d12_trace::record("ID3D12GraphicsCommandList7::Barrier");
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        for (UINT32 g = 0; g < groups; ++g) {
            for (UINT32 i = 0; i < group[g].NumBarriers; ++i) {
                switch (group[g].Type) {
                case D3D12_BARRIER_TYPE_GLOBAL: {
                    const auto& b = group[g].pGlobalBarriers[i];
                    check(list_.barrier(recity::GlobalBarrier{u(b.SyncBefore), u(b.SyncAfter), u(b.AccessBefore),
                                                               u(b.AccessAfter)}));
                    break;
                }
                case D3D12_BARRIER_TYPE_BUFFER: {
                    const auto& b = group[g].pBufferBarriers[i];
                    check(list_.barrier(recity::BufferBarrier{u(b.SyncBefore), u(b.SyncAfter), u(b.AccessBefore),
                                                               u(b.AccessAfter), resource_id(b.pResource)}));
                    break;
                }
                case D3D12_BARRIER_TYPE_TEXTURE: {
                    const auto& b = group[g].pTextureBarriers[i];
                    const auto& r = b.Subresources;
                    check(list_.barrier(recity::TextureBarrier{
                        u(b.SyncBefore), u(b.SyncAfter), u(b.AccessBefore), u(b.AccessAfter), u(b.LayoutBefore),
                        u(b.LayoutAfter), resource_id(b.pResource),
                        {r.IndexOrFirstMipLevel, r.NumMipLevels, r.FirstArraySlice, r.NumArraySlices, r.FirstPlane,
                         r.NumPlanes},
                        u(b.Flags)}));
                    break;
                }
                default:
                    check(false);
                }
            }
        }
    }

    void STDMETHODCALLTYPE CopyBufferRegion(ID3D12Resource* dst, UINT64 dst_offset, ID3D12Resource* src,
                                            UINT64 src_offset, UINT64 bytes) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::CopyBufferRegion");
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        check(list_.copy_buffer({resource_id(dst), dst_offset, resource_id(src), src_offset, bytes}));
    }

    void STDMETHODCALLTYPE CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z,
                                             const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::CopyTextureRegion");
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        if (!dst || !src) return check(false);
        recity::CopyTexture copy{location(*dst), x, y, z, location(*src), box != nullptr, {}};
        if (box) copy.box = {box->left, box->top, box->front, box->right, box->bottom, box->back};
        check(list_.copy_texture(copy));
    }

    void STDMETHODCALLTYPE CopyResource(ID3D12Resource* dst, ID3D12Resource* src) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::CopyResource");
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        check(list_.copy_resource({resource_id(dst), resource_id(src)}));
    }

    // The format picks the member of a typeless family to resolve as; the textures' own format is used.
    void STDMETHODCALLTYPE ResolveSubresource(ID3D12Resource* dst, UINT dst_subresource, ID3D12Resource* src,
                                              UINT src_subresource, DXGI_FORMAT) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::ResolveSubresource");
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        check(list_.resolve_subresource({resource_id(dst), dst_subresource, resource_id(src), src_subresource}));
    }

    void STDMETHODCALLTYPE ResolveSubresourceRegion(ID3D12Resource* dst, UINT dst_subresource, UINT x, UINT y,
                                                     ID3D12Resource* src, UINT src_subresource, D3D12_RECT* rect,
                                                     DXGI_FORMAT format, D3D12_RESOLVE_MODE mode) override {
        d3d12_trace::record("ID3D12GraphicsCommandList1::ResolveSubresourceRegion");
        if (type_ != D3D12_COMMAND_LIST_TYPE_DIRECT || mode != D3D12_RESOLVE_MODE_AVERAGE ||
            !color_resolve_format_matches(format, dst, src))
            return check(false);
        recity::ResolveRegion region{x, y, std::nullopt};
        if (rect) region.src_rect = recity::Rect{rect->left, rect->top, rect->right, rect->bottom};
        check(list_.resolve_subresource({resource_id(dst), dst_subresource, resource_id(src), src_subresource, region}));
    }

    // A null buffer turns predication off (docs/d3d12_vulkan.md section 4.7). Bundles may not set it.
    void STDMETHODCALLTYPE SetPredication(ID3D12Resource* buffer, UINT64 offset, D3D12_PREDICATION_OP op) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::SetPredication");
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        check(list_.set_predication({resource_id(buffer), offset, u(op)}));
    }

    void STDMETHODCALLTYPE ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE view, const FLOAT color[4], UINT count,
                                                 const D3D12_RECT* rects) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::ClearRenderTargetView");
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        if (!view.ptr || !color) return check(false);
        check(list_.clear_render_target(*reinterpret_cast<const recity::TargetView*>(view.ptr),
                                        {color[0], color[1], color[2], color[3]}, to_rects(count, rects)));
    }

    void STDMETHODCALLTYPE ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE view, D3D12_CLEAR_FLAGS flags,
                                                 FLOAT depth, UINT8 stencil, UINT count,
                                                 const D3D12_RECT* rects) override {
        d3d12_trace::record("ID3D12GraphicsCommandList::ClearDepthStencilView");
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        if (!view.ptr) return check(false);
        check(list_.clear_depth_stencil(*reinterpret_cast<const recity::TargetView*>(view.ptr), u(flags), depth,
                                        stencil, to_rects(count, rects)));
    }

    // A null region discards the whole resource. Not allowed in a bundle.
    void STDMETHODCALLTYPE DiscardResource(ID3D12Resource* resource, const D3D12_DISCARD_REGION* region) override {
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE) return check(false);
        if (!region) return check(list_.discard({resource_id(resource), 0, 0, false, true}));
        if (region->NumRects && !region->pRects) return check(false);
        check(list_.discard({resource_id(resource), region->FirstSubresource, region->NumSubresources,
                             region->NumRects != 0}));
    }

    // GCL2. A null pModes means DEFAULT for every write. The address is resolved when the list is executed.
    // Allowed in a bundle (the API restrictions table of "Recording command lists and bundles").
    void STDMETHODCALLTYPE WriteBufferImmediate(UINT count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER* params,
                                                const D3D12_WRITEBUFFERIMMEDIATE_MODE* modes) override {
        if (count && !params) return check(false);
        for (UINT i = 0; i < count; ++i)
            check(list_.write_immediate({params[i].Dest, params[i].Value, modes ? u(modes[i]) : 0}));
    }

    // GCL1. Not allowed in a bundle, as no copy is.
    void STDMETHODCALLTYPE AtomicCopyBufferUINT(ID3D12Resource* dst, UINT64 dst_offset, ID3D12Resource* src,
                                                UINT64 src_offset, UINT count, ID3D12Resource* const* resources,
                                                const D3D12_SUBRESOURCE_RANGE_UINT64* ranges) override {
        atomic_copy(4, dst, dst_offset, src, src_offset, count, resources, ranges);
    }
    void STDMETHODCALLTYPE AtomicCopyBufferUINT64(ID3D12Resource* dst, UINT64 dst_offset, ID3D12Resource* src,
                                                  UINT64 src_offset, UINT count, ID3D12Resource* const* resources,
                                                  const D3D12_SUBRESOURCE_RANGE_UINT64* ranges) override {
        atomic_copy(8, dst, dst_offset, src, src_offset, count, resources, ranges);
    }

    // The CPU handle's slot holds the view as the GFX10 descriptor a shader would load (docs/d3d12_vulkan.md
    // section 3.4): a T# for a texture, a V# for a buffer. It is read now, because the slot may be rewritten before
    // the list runs. The GPU handle names the same view in a shader-visible heap and is not needed.
    void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE view,
                                                        ID3D12Resource* resource, const UINT values[4], UINT count,
                                                        const D3D12_RECT* rects) override {
        if (!values) return check(false);
        clear_unordered_access(view, resource, false, {values[0], values[1], values[2], values[3]}, count, rects);
    }

    void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE view,
                                                         ID3D12Resource* resource, const FLOAT values[4], UINT count,
                                                         const D3D12_RECT* rects) override {
        if (!values) return check(false);
        clear_unordered_access(view, resource, true,
                               {std::bit_cast<std::uint32_t>(values[0]), std::bit_cast<std::uint32_t>(values[1]),
                                std::bit_cast<std::uint32_t>(values[2]), std::bit_cast<std::uint32_t>(values[3])},
                               count, rects);
    }

    // Queries (docs/d3d12_vulkan.md section 4.6). Heap types, index ranges and the destination buffer are checked
    // at ExecuteCommandLists, when the heap and the buffer are known.
    void STDMETHODCALLTYPE BeginQuery(ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT index) override {
        check(list_.begin_query({query_heap_id(heap), u(type), index}));
    }

    void STDMETHODCALLTYPE EndQuery(ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT index) override {
        check(list_.end_query({query_heap_id(heap), u(type), index}));
    }

    void STDMETHODCALLTYPE ResolveQueryData(ID3D12QueryHeap* heap, D3D12_QUERY_TYPE type, UINT first, UINT count,
                                            ID3D12Resource* dst, UINT64 offset) override {
        check(list_.resolve_queries({query_heap_id(heap), u(type), first, count, resource_id(dst), offset}));
    }

    // GCL8. Vulkan can set the two faces independently with vkCmdSetStencilReference(VK_STENCIL_FACE_FRONT_BIT /
    // BACK_BIT), but that state only matters when a pipeline uses it, and this layer has no pipeline or draw path
    // yet. Retain the values for that path and report that nothing consumed them, rather than emit a call whose
    // effect no later command can observe.
    void STDMETHODCALLTYPE OMSetFrontAndBackStencilRef(UINT front, UINT back) override {
        d3d12_trace::record("ID3D12GraphicsCommandList8::OMSetFrontAndBackStencilRef");
        if (list_.closed()) return check(false);
        front_stencil_ref_ = front;
        back_stencil_ref_ = back;
        stencil_ref_set_ = true;
        stub("ID3D12GraphicsCommandList8::OMSetFrontAndBackStencilRef (recorded; no pipeline path applies it)");
    }

    static GraphicsCommandList* from(IUnknown* object) { return Child::from<GraphicsCommandList>(object); }

private:
    template<class E>
    static std::uint32_t u(E value) {
        return static_cast<std::uint32_t>(value);
    }

    static recity::CopyLocation location(const D3D12_TEXTURE_COPY_LOCATION& l) {
        if (l.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
            const auto& f = l.PlacedFootprint;
            return {resource_id(l.pResource), true, 0, f.Offset, f.Footprint.Width, f.Footprint.Height,
                    f.Footprint.Depth, f.Footprint.RowPitch};
        }
        return {resource_id(l.pResource), false, l.SubresourceIndex, 0, 0, 0, 0, 0};
    }

    static std::vector<recity::Rect> to_rects(UINT count, const D3D12_RECT* rects) {
        std::vector<recity::Rect> out;
        for (UINT i = 0; rects && i < count; ++i)
            out.push_back({rects[i].left, rects[i].top, rects[i].right, rects[i].bottom});
        return out;
    }

    void check(bool ok) {
        if (!ok) invalid_ = true;
    }

    void check_graphics(bool ok, const std::source_location& caller = std::source_location::current()) {
        if (ok) return;
        if (!invalid_graphics_ && d3d12_trace::enabled())
            std::fprintf(stderr, "[rt] d3d12: invalid recording in %s (line %u)\n", caller.function_name(),
                         unsigned(caller.line()));
        invalid_graphics_ = true;
        check(false);
    }

    void atomic_copy(std::uint32_t bytes, ID3D12Resource* dst, UINT64 dst_offset, ID3D12Resource* src,
                     UINT64 src_offset, UINT count, ID3D12Resource* const* resources,
                     const D3D12_SUBRESOURCE_RANGE_UINT64* ranges) {
        if (type_ == D3D12_COMMAND_LIST_TYPE_BUNDLE || (count && (!resources || !ranges))) return check(false);
        recity::AtomicCopyBuffer copy{resource_id(dst), dst_offset, resource_id(src), src_offset, bytes, {}};
        for (UINT i = 0; i < count; ++i)
            copy.dependencies.push_back(
                {resource_id(resources[i]), ranges[i].Subresource, ranges[i].Range.Begin, ranges[i].Range.End});
        check(list_.atomic_copy(copy));
    }

    void clear_unordered_access(D3D12_CPU_DESCRIPTOR_HANDLE view, ID3D12Resource* resource, bool is_float,
                                const std::array<std::uint32_t, 4>& values, UINT count, const D3D12_RECT* rects) {
        recity::UavView target{};
        if (!view.ptr || !resource || !unordered_access_view(view, resource, target)) return check(false);
        check(list_.clear_unordered_access(target, is_float, values, to_rects(count, rects)));
    }

    // The Vulkan format a descriptor's FORMAT and DST_SEL name: a UAV has no component mapping of its own, so its
    // DST_SEL is the one its format reads R, G, B, A with (gfx10::format_swizzle), which tells B8G8R8A8 from
    // R8G8B8A8. VK_FORMAT_UNDEFINED: not a format the table has.
    static VkFormat descriptor_format(std::uint32_t code, const recity::gfx10::Swizzle& swizzle) {
        for (const auto& row : recity::gfx10::format_table)
            if (row.gfx10 == code && row.channels == swizzle) return row.vulkan;
        return recity::gfx10::vulkan_format(code);
    }

    // A V#: stride 0 and no format is a raw buffer of NUM_RECORDS bytes, a stride without a format a structured one
    // of NUM_RECORDS records, and a format a typed one of NUM_RECORDS elements. Its address is a GPU VA, so the
    // view starts at that minus the resource's own.
    static bool unordered_access_view(D3D12_CPU_DESCRIPTOR_HANDLE handle, ID3D12Resource* resource,
                                      recity::UavView& out) {
        namespace g = recity::gfx10;
        g::ImageWords words{};
        std::memcpy(words.data(), reinterpret_cast<const void*>(handle.ptr), sizeof(words));
        out.resource = resource_id(resource);
        if (g::is_image(words)) {
            g::Image image{};
            if (!g::decode(words, image)) return false;
            const bool volume = image.type == g::ImageType::image_3d;
            out.buffer = false;
            out.format = std::uint32_t(descriptor_format(image.format, image.swizzle));
            out.mip = image.first_mip;
            out.first_layer = volume ? 0 : image.first_layer;  // a 3D view clears every slice of its mip
            out.layer_count = volume ? 1 : image.layer_count;
            return out.format != VK_FORMAT_UNDEFINED;
        }
        g::BufferWords buffer_words{};
        std::memcpy(buffer_words.data(), words.data(), sizeof(buffer_words));
        g::Buffer buffer{};
        if (!g::decode(buffer_words, buffer)) return false;
        const UINT64 base = resource->GetGPUVirtualAddress();
        if (buffer.address < base) return false;
        out.buffer = true;
        out.offset = buffer.address - base;
        if (buffer.format) {
            const VkFormat format = descriptor_format(buffer.format, buffer.swizzle);
            const auto* layout = recity::uav_clear::layout(format);
            if (!layout) return false;  // not a typed-UAV format
            out.format = std::uint32_t(format);
            out.element_size = layout->bytes;
            out.size = std::uint64_t(buffer.num_records) * layout->bytes;
        } else if (buffer.stride) {
            out.element_size = buffer.stride;
            out.size = std::uint64_t(buffer.num_records) * buffer.stride;
        } else {
            out.element_size = 4;
            out.size = buffer.num_records;
        }
        return true;
    }

    D3D12_COMMAND_LIST_TYPE type_;
    template<class T>
    static std::shared_ptr<T> retain(T* object) {
        if (!object) return {};
        object->AddRef();
        return std::shared_ptr<T>(object, [](T* p) { p->Release(); });
    }
    bool graphics_recording() const { return !list_.closed() && type_ == D3D12_COMMAND_LIST_TYPE_DIRECT; }

    void record_draw(UINT vertices, UINT instances, UINT first_vertex, UINT first_instance,
                     std::optional<recity::IndexedDraw> indexed) {
        if (!graphics_recording() || !pipeline_owner_ || !root_ || root_.get() != pipeline_root_ ||
            topology_ != D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST || !target_.resource || !viewport_set_ || !scissor_set_)
            return check_graphics(false);
        if (!instances || !(indexed ? indexed->count : vertices)) return;
        if (indexed && !indexed->within_view()) return check_graphics(false);
        if (vertex_fetch_bytes_) {
            const auto& view = vertex_buffer_;
            if (!view.address || view.address % 4 || view.stride % 4 || view.stride > 2048 ||
                (view.stride && view.stride < vertex_fetch_bytes_) || view.size < vertex_fetch_bytes_)
                return check_graphics(false);
            // GPU-written indices can reach outside the bounded vertex view. With a zero stride
            // every index fetches the same checked element.
            if (indexed && view.stride && !robust_vertex_fetch_) return check_graphics(false);
            if (!indexed) {
                const std::uint64_t last = std::uint64_t(first_vertex) + vertices - 1;
                if (last * view.stride > view.size - vertex_fetch_bytes_) return check_graphics(false);
            }
        }
        if ((tables_set_ & tables_required_) != tables_required_) return check_graphics(false);
        recity::GraphicsDraw draw{target_, reinterpret_cast<std::uintptr_t>(pipeline_),
                          reinterpret_cast<std::uintptr_t>(root_signature_pipeline_layout(root_.get())), pipeline_owner_,
                          viewport_, scissor_, constants_, vertices, instances, first_vertex, first_instance,
                          vertex_fetch_bytes_ ? vertex_buffer_ : recity::VertexBufferView{}, indexed};
        if (tables_required_ || direct_heaps_) {
            if (((direct_heaps_ & 1) && !heaps_[0]) || ((direct_heaps_ & 2) && !heaps_[1]))
                return check_graphics(false);
            const auto& heap = heaps_[0] ? heap_bindings_[0] : heap_bindings_[1];
            draw.constants.resize(36); // s0..s31, heap_base, code_base
            for (UINT i = 0; i < heap_bindings_.size(); ++i) {
                if (!(direct_heaps_ & (1u << i))) continue;
                const UINT word = i == 0 ? kDirectResourceSgpr : kDirectSamplerSgpr;
                const auto start = heap_bindings_[i].start; // guest offset, translated relative to arena_base
                draw.constants[word] = UINT(start);
                draw.constants[word + 1] = UINT(start >> 32);
            }
            draw.constants[32] = UINT(heap.arena_base);
            draw.constants[33] = UINT(heap.arena_base >> 32);
            draw.descriptor_set = reinterpret_cast<std::uintptr_t>(heap.set);
            draw.heap_owners = {heaps_[0], heaps_[1]};
        }
        check_graphics(list_.draw(std::move(draw)));
    }
    void set_constants(UINT index, UINT count, const void* values, UINT offset) {
        UINT first = 0, size = 0;
        if (!graphics_recording() || !graphics_root_constant_range(root_.get(), index, first, size) ||
            offset > size || count > size - offset || (count && !values)) return check_graphics(false);
        if (!count) return;
        const auto end = first + offset + count;
        if (constants_.size() < end) constants_.resize(end);
        std::memcpy(constants_.data() + first + offset, values, count * sizeof(UINT));
    }

    IUnknown* owner_;  // retained by Child::attach_device
    std::shared_ptr<ID3D12RootSignature> root_;
    std::shared_ptr<ID3D12PipelineState> pipeline_owner_;
    ID3D12RootSignature* pipeline_root_ = nullptr;  // retained by the pipeline
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    recity::VertexBufferView vertex_buffer_{};
    recity::IndexBufferView index_buffer_{};
    UINT vertex_fetch_bytes_ = 0;
    bool robust_vertex_fetch_ = false;
    std::vector<std::uint32_t> constants_;
    std::array<std::shared_ptr<ID3D12DescriptorHeap>, 2> heaps_{};
    std::array<GraphicsDescriptorHeap, 2> heap_bindings_{};
    UINT tables_required_ = 0, tables_set_ = 0, direct_heaps_ = 0;
    D3D12_PRIMITIVE_TOPOLOGY topology_ = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    recity::TargetView target_{};
    std::array<float, 6> viewport_{};
    recity::Rect scissor_{};
    bool viewport_set_ = false, scissor_set_ = false;
    recity::CommandList list_;
    bool invalid_ = false;
    bool invalid_graphics_ = false;
    UINT front_stencil_ref_ = 0;
    UINT back_stencil_ref_ = 0;
    bool stencil_ref_set_ = false;
};

class Fence final
    : public Child<Fence, ID3D12Fence1Stubs, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable, ID3D12Fence,
                    ID3D12Fence1> {
public:
    // {b4c39e02-6f71-4d8a-b25e-3e9d0f6c1a88}
    static constexpr GUID kTag{0xb4c39e02, 0x6f71, 0x4d8a, {0xb2, 0x5e, 0x3e, 0x9d, 0x0f, 0x6c, 0x1a, 0x88}};

    Fence(recity::VulkanContext& context, UINT64 initial, D3D12_FENCE_FLAGS flags)
        : fence_(context, initial), flags_(flags), highest_(initial) {}

    ~Fence() override {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        changed_.notify_all();
        if (waiter_.joinable()) waiter_.join();
    }

    bool ok() const { return fence_.semaphore() != VK_NULL_HANDLE; }
    VkSemaphore semaphore() const { return fence_.semaphore(); }

    // A Vulkan timeline only increases; D3D12 allows setting a fence lower. Such a signal is reported and dropped.
    bool claim(UINT64 value) {
        UINT64 current = highest_.load();
        while (value > current)
            if (highest_.compare_exchange_weak(current, value)) return true;
        std::fprintf(stderr, "[rt] d3d12: fence signal %llu is not above %llu; Vulkan timelines cannot go back\n",
                     static_cast<unsigned long long>(value), static_cast<unsigned long long>(current));
        return false;
    }

    UINT64 STDMETHODCALLTYPE GetCompletedValue() override { return fence_.completed(); }
    D3D12_FENCE_FLAGS STDMETHODCALLTYPE GetCreationFlags() override { return flags_; }

    HRESULT STDMETHODCALLTYPE Signal(UINT64 value) override {
        if (claim(value) && !fence_.signal(value)) return E_FAIL;
        return S_OK;
    }

    // A null event blocks until the value is reached, as D3D12 does.
    HRESULT STDMETHODCALLTYPE SetEventOnCompletion(UINT64 value, HANDLE event) override {
        if (fence_.completed() >= value) {
            if (event) SetEvent(event);
            return S_OK;
        }
        if (!event) return fence_.wait(value, UINT64_MAX) ? S_OK : E_FAIL;
        {
            std::lock_guard lock(mutex_);
            pending_.emplace_back(value, event);
            if (!waiter_.joinable()) waiter_ = std::thread([this] { wait_loop(); });
        }
        changed_.notify_all();
        return S_OK;
    }

    static Fence* from(IUnknown* object) { return Child::from<Fence>(object); }

private:
    void wait_loop() {
        std::unique_lock lock(mutex_);
        while (true) {
            changed_.wait(lock, [this] { return stop_ || !pending_.empty(); });
            if (stop_) return;
            UINT64 lowest = UINT64_MAX;
            for (const auto& entry : pending_) lowest = std::min(lowest, entry.first);
            lock.unlock();
            fence_.wait(lowest, 10'000'000);  // 10 ms, so destruction is never held up for long
            const UINT64 done = fence_.completed();
            lock.lock();
            std::erase_if(pending_, [done](const auto& entry) {
                if (entry.first > done) return false;
                SetEvent(entry.second);
                return true;
            });
        }
    }

    recity::VulkanFence fence_;
    D3D12_FENCE_FLAGS flags_;
    std::atomic<UINT64> highest_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::pair<UINT64, HANDLE>> pending_;
    std::thread waiter_;
    bool stop_ = false;
};

class CommandQueue final
    : public Child<CommandQueue, ID3D12CommandQueueStubs, ID3D12Object, ID3D12DeviceChild, ID3D12Pageable,
                    ID3D12CommandQueue> {
public:
    // {e1a85d76-0b3f-4c29-a7d4-58f2c6e0b913}
    static constexpr GUID kTag{0xe1a85d76, 0x0b3f, 0x4c29, {0xa7, 0xd4, 0x58, 0xf2, 0xc6, 0xe0, 0xb9, 0x13}};

    CommandQueue(recity::VulkanContext& context, VkQueue queue, std::uint32_t family,
                 const D3D12_COMMAND_QUEUE_DESC& desc)
        : desc_(desc), context_(context), queue_(context, queue, family) {}

    bool ok() const { return queue_.ok(); }
    recity::ReplayResult last_result() const { return last_result_; }

    D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc() override {
        d3d12_trace::record("ID3D12CommandQueue::GetDesc");
        return desc_;
    }

    void STDMETHODCALLTYPE ExecuteCommandLists(UINT count, ID3D12CommandList* const* lists) override {
        constexpr auto method = "ID3D12CommandQueue::ExecuteCommandLists";
        std::lock_guard lock(mutex_);
        std::vector<const recity::CommandList*> recorded;
        for (UINT i = 0; i < count; ++i) {
            const GraphicsCommandList* list = GraphicsCommandList::from(lists[i]);
            if (!list || list->has_invalid_graphics() || list->type() == D3D12_COMMAND_LIST_TYPE_BUNDLE) {
                std::fprintf(stderr, "[rt] d3d12: ExecuteCommandLists: cannot execute list %u\n", i);
                last_result_ = recity::ReplayResult::unsupported;
                d3d12_trace::record(method, "failed");
                return;
            }
            recorded.push_back(&list->commands());
        }
        last_result_ = queue_.execute(recorded);
        d3d12_trace::record(method, last_result_ == recity::ReplayResult::success ? "ok" : "failed");
        if (last_result_ != recity::ReplayResult::success)
            std::fprintf(stderr, "[rt] d3d12: ExecuteCommandLists failed: %s; nothing was submitted\n",
                         name(last_result_));
    }

    // Reserved resources are fully backed at creation (docs/d3d12_vulkan.md section 4.2), so tile mappings are not
    // emulated: every tile keeps its own memory. What that loses is reported once each: two resources mapped to the
    // same heap tiles do not alias, and a tile unmapped (or remapped) keeps its contents.
    void STDMETHODCALLTYPE UpdateTileMappings(ID3D12Resource*, UINT, const D3D12_TILED_RESOURCE_COORDINATE*,
                                              const D3D12_TILE_REGION_SIZE*, ID3D12Heap*, UINT,
                                              const D3D12_TILE_RANGE_FLAGS*, const UINT*, const UINT*,
                                              D3D12_TILE_MAPPING_FLAGS) override {
        d3d12_trace::record("ID3D12CommandQueue::UpdateTileMappings", "ignored");
        note_once("ID3D12CommandQueue::UpdateTileMappings ignored: reserved resources are fully backed, mappings are not emulated");
    }

    void STDMETHODCALLTYPE CopyTileMappings(ID3D12Resource*, const D3D12_TILED_RESOURCE_COORDINATE*, ID3D12Resource*,
                                            const D3D12_TILED_RESOURCE_COORDINATE*, const D3D12_TILE_REGION_SIZE*,
                                            D3D12_TILE_MAPPING_FLAGS) override {
        d3d12_trace::record("ID3D12CommandQueue::CopyTileMappings", "ignored");
        note_once("ID3D12CommandQueue::CopyTileMappings ignored: reserved resources are fully backed, mappings are not emulated");
    }

    HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence* fence, UINT64 value) override {
        constexpr auto method = "ID3D12CommandQueue::Signal";
        Fence* f = Fence::from(fence);
        if (!f) return d3d12_trace::result(method, E_INVALIDARG);
        std::lock_guard lock(mutex_);
        if (!f->claim(value)) return d3d12_trace::result(method, S_OK);
        return d3d12_trace::result(method, queue_.signal(f->semaphore(), value) ? S_OK : E_FAIL);
    }

    HRESULT STDMETHODCALLTYPE Wait(ID3D12Fence* fence, UINT64 value) override {
        constexpr auto method = "ID3D12CommandQueue::Wait";
        Fence* f = Fence::from(fence);
        if (!f) return d3d12_trace::result(method, E_INVALIDARG);
        std::lock_guard lock(mutex_);
        queue_.wait(f->semaphore(), value);
        return d3d12_trace::result(method, S_OK);
    }

    // Ticks per second of the timestamps EndQuery writes: one tick is timestampPeriod nanoseconds. Every D3D12
    // queue of the device shares one VkQueue, so they share one frequency. E_FAIL when that queue has no
    // timestamps (timestampValidBits 0), as D3D12 reports for a queue that does not support them.
    HRESULT STDMETHODCALLTYPE GetTimestampFrequency(UINT64* frequency) override {
        if (!frequency) return E_INVALIDARG;
        const double period = context_.timestamp_period();
        if (!(period > 0)) return E_FAIL;
        *frequency = static_cast<UINT64>(1e9 / period + 0.5);
        return S_OK;
    }

    static CommandQueue* from(IUnknown* object) { return Child::from<CommandQueue>(object); }

private:
    D3D12_COMMAND_QUEUE_DESC desc_;
    recity::VulkanContext& context_;
    std::mutex mutex_;
    recity::VulkanQueue queue_;
    recity::ReplayResult last_result_ = recity::ReplayResult::success;
};

}  // namespace

HRESULT create_command_queue(recity::VulkanContext& context, VkQueue queue, std::uint32_t queue_family,
                             const D3D12_COMMAND_QUEUE_DESC& desc, REFIID riid, void** out, IUnknown* device) {
    if (!out) return E_POINTER;
    *out = nullptr;
    auto* object = new CommandQueue(context, queue, queue_family, desc);
    if (!object->ok()) {
        object->Release();
        return E_FAIL;
    }
    object->attach_device(device);
    return hand_out(object, riid, out);
}

HRESULT create_command_allocator(D3D12_COMMAND_LIST_TYPE type, REFIID riid, void** out, IUnknown* device) {
    if (!out) return E_POINTER;
    *out = nullptr;
    auto* object = new CommandAllocator(type);
    object->attach_device(device);
    return hand_out(object, riid, out);
}

HRESULT create_command_list(D3D12_COMMAND_LIST_TYPE type, ID3D12CommandAllocator* allocator, REFIID riid,
                            void** out, IUnknown* device, ID3D12PipelineState* state) {
    if (!out) return E_POINTER;
    *out = nullptr;
    CommandAllocator* command_allocator = CommandAllocator::from(allocator);
    if (!command_allocator || command_allocator->type() != type) return E_INVALIDARG;
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_BUNDLE)
        stub("create_command_list(non-direct type)");
    auto* object = new GraphicsCommandList(type, device);  // created open, as D3D12 does
    if (state && !object->bind_pipeline(state)) {
        object->Release();
        return E_INVALIDARG;
    }
    object->attach_device(device);
    return hand_out(object, riid, out);
}

HRESULT create_fence(recity::VulkanContext& context, UINT64 initial_value, D3D12_FENCE_FLAGS flags, REFIID riid,
                     void** out, IUnknown* device) {
    if (!out) return E_POINTER;
    *out = nullptr;
    auto* object = new Fence(context, initial_value, flags);
    if (!object->ok()) {
        object->Release();
        return E_FAIL;
    }
    object->attach_device(device);
    return hand_out(object, riid, out);
}

recity::ReplayResult last_execute_result(ID3D12CommandQueue* queue) {
    const CommandQueue* q = CommandQueue::from(queue);
    return q ? q->last_result() : recity::ReplayResult::unsupported;
}

bool front_back_stencil_ref(ID3D12GraphicsCommandList8* list, UINT& front, UINT& back) {
    const GraphicsCommandList* l = GraphicsCommandList::from(list);
    if (!l) return false;
    front = l->front_stencil_ref();
    back = l->back_stencil_ref();
    return true;
}

}  // namespace rt::d3d12
