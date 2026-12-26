// xg_xs.dll: the console's texture layout library. The game executable (1.0.2.1) imports two functions from it.
//
// Measured from the call sites in the executable, read statically (shapes and checks only):
//   HRESULT XGSuggestSwizzleMode(const desc*, 0, uint32_t* mode)
//     2 call sites, both in the game's helper that fills a texture description before XGCreateTextureComputer. The
//     out pointer is a 32-bit field of that description, which the helper first sets to 0 and, when the mode is
//     known, writes itself as 0x100 | mode. The HRESULT is only passed back up; no caller branches on it.
//   HRESULT XGCreateTextureComputer(const desc*, computer** out)
//     4 call sites. Two test the HRESULT and take their failure path when it is negative; two ignore it and call
//     through *out at once. On the computer the callers use vtable slot 1 after they are done (3 sites, read as
//     Release; no site calls slot 0, read as AddRef, nor QueryInterface), slot 2 with one out pointer to a large
//     stack structure (2 sites), slot 8 with six arguments in a loop over subresources (1 site) and slot 10 with
//     seven arguments (1 site). No site reads the return value of slots 2, 8 or 10.
//
// The runtime models the console linear layout for slots 2-9 (xbox_texture_layout.h) and, for slot 10, the console
// tiled layouts too (runtime/src/gfx10_texture_layout.h), so:
// - XGSuggestSwizzleMode recommends the linear mode (0) in the encoding the caller's helper uses (0x100 | mode): the
//   helper leaves the description's swizzle field 0 when it calls XG because it could not choose a tiled mode, and
//   the layer's own textures are not expected to be console-tiled. The HRESULT is only passed back up (the title's
//   helper caller at game+0x4eccca2 returns it and no caller branches on it).
// - XGCreateTextureComputer answers S_OK with a computer that keeps the caller's 56-byte description and resolves it
//   with xbox_texture_layout.h; the two checking callers (slot 2 GetResourceLayout) and the two ignoring the HRESULT
//   (slots 8 and 10) all get a usable object.
// - Slot 8 copies a subresource of a linear-layout texture (`Layout` 0x100, the Xbox linear layout the suggestion
//   above returns; the title's texture uploads use only these): the destination is the subresource's offset in that
//   layout (D3D12 order, mip + layer * mipLevels; a volume has one layer and its depth slices are inside a
//   subresource), with rows padded to 256 bytes and subresources 512-byte aligned as xbox_texture_layout.h models.
//   Each source row is copied with the source row pitch, at most the layout's padded row. A non-linear layout,
//   unknown format or out-of-range subresource is refused (E_NOTIMPL / E_INVALIDARG) without writing. Slot 2 fills
//   the measured 0x1b38-byte resource layout (header, one plane, fifteen mip entries: 256-byte rows, 512-aligned
//   subresources, 64 KiB total). Slots 3-6 and 9 also read the linear layout.
// - Slot 10 (GetResourceTiling, in the D3D12 device method's shape with the computer standing in for the
//   resource) reports the console tiling: the linear layout (0x100 or unset) answers from the shared
//   resource_tiling.h model, and the console tiled layouts (0x102 SW_256B_D, 0x105 SW_4KB_S, 0x10a SW_64KB_D) answer
//   from runtime/src/gfx10_texture_layout.h: the mip tail at offset 0, mips smallest first, slice-major arrays and
//   thick 3D blocks; each standard mip reports its start tile index (64 KiB units, which the title's streamer
//   shifts into its file-virtual offset) and tile count, packed mips D3D12_PACKED_TILE, and the standard tile
//   shape only when a tile block fills a 64 KiB tile. Slots 2-9 still model only the linear layout.
// - Slot 0 and slot 1 stay no-ops (the computer is one object per create, not freed). Every other slot, up to kSlots,
//   prints its index and caller once and returns E_NOTIMPL without writing its arguments, so a caller's own
//   zero-filled outputs stay zero and a stack structure the caller did not fill stays as it was.
// Hypothesis, not measured: slots 0 and 1 being AddRef and Release; the meaning of slots 2, 8 and 10; that callers
// reach no slot above kSlots - 1 (the computer is also stored in an object at one site and may be called later).
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include "shims.h"
#include "xbox_texture_layout.h"
#include "../src/gfx10_texture_layout.h"
#include "../src/resource_tiling.h"
#include "xg_xs.h"

namespace {

constexpr HRESULT kNotImpl = static_cast<HRESULT>(rt::shims::kENotImpl);
constexpr size_t kSlots = 32;

// Prints once per entry point; `slot` is the vtable index for a computer method, or -1 for an export.
void warn_once(std::atomic<bool>& warned, const char* what, int slot, const void* caller) {
    if (warned.exchange(true, std::memory_order_relaxed)) return;
    char name[64];
    if (slot < 0) std::snprintf(name, sizeof(name), "%s", what);
    else std::snprintf(name, sizeof(name), "%s%d", what, slot);
    std::fprintf(stderr, "[rt] xg_xs: %s: no console texture layout on the PC; E_NOTIMPL (caller %s, logged once)\n",
                 name, rt::shims::module_offset(reinterpret_cast<uint64_t>(caller)).c_str());
}

ULONG __stdcall computer_add_ref(void*) { return 1; }
ULONG __stdcall computer_release(void*) { return 1; }

template <size_t Slot>
HRESULT __stdcall computer_slot(void*) {
    static std::atomic<bool> warned{false};
    warn_once(warned, "texture computer slot ", static_cast<int>(Slot), _ReturnAddress());
    return kNotImpl;
}

struct Computer {
    const void* const* vtable;
    std::uint8_t desc[56];  // the D3D12_RESOURCE_DESC the computer was made for
};

std::uint32_t rd32(const std::uint8_t* b, std::size_t at) {
    std::uint32_t v = 0;
    std::memcpy(&v, b + at, sizeof(v));
    return v;
}
std::uint64_t rd64(const std::uint8_t* b, std::size_t at) {
    std::uint64_t v = 0;
    std::memcpy(&v, b + at, sizeof(v));
    return v;
}
std::uint16_t rd16(const std::uint8_t* b, std::size_t at) {
    std::uint16_t v = 0;
    std::memcpy(&v, b + at, sizeof(v));
    return v;
}

// The 56-byte D3D12_RESOURCE_DESC stored at XGCreateTextureComputer resolves for the linear layout when its layout
// word is 0x100 (or unset) and its format/size are modelled.
bool resolve_linear(const std::uint8_t* d, rt::xbox_texture::LinearTexture& texture) {
    if (rd32(d, 44) != rt::xbox_texture::linear_layout && rd32(d, 44) != 0) return false;
    if (!rt::xbox_texture::format_info(rd32(d, 32)).bytes_per_block) return false;
    const std::uint32_t dimension = rd32(d, 0);
    const std::uint64_t width = rd64(d, 16);
    const std::uint32_t height = rd32(d, 24);
    const std::uint32_t depth_or_array = rd16(d, 28);
    const std::uint32_t mip_levels = rd16(d, 30);
    const std::uint32_t format = rd32(d, 32);
    return rt::xbox_texture::make_linear_texture(dimension, width, height, depth_or_array, mip_levels, format,
                                                 texture);
}

// The console's tiled layout words: 0x100 | swizzle for the three swizzles the description helper picks when it
// chooses a tiled mode (0x102 SW_256B_D, 0x105 SW_4KB_S, 0x10a SW_64KB_D).
bool tiled_layout_word(std::uint32_t layout) {
    if ((layout & 0xff00u) != rt::xbox_texture::linear_layout) return false;
    const std::uint32_t swizzle = layout & 0xffu;
    return swizzle == 2 || swizzle == 5 || swizzle == 10;
}

// Resolve the 56-byte description for a tiled layout. Samples are not modelled (SampleCount must be 0 or 1), and
// the element size comes from the measured format table (xbox_texture_layout.h); tiled_texture_layout refuses
// what it cannot place. An unset mip count is treated as one, as the reference computer does.
bool resolve_tiled(const std::uint8_t* d, recity::gfx10::TiledTextureLayout& layout) {
    const std::uint32_t layout_word = rd32(d, 44);
    if (!tiled_layout_word(layout_word)) return false;
    if (rd32(d, 36) > 1) return false;  // SampleCount
    const auto info = rt::xbox_texture::format_info(rd32(d, 32));
    if (!info.bytes_per_block) return false;
    recity::gfx10::TiledLayoutDesc desc;
    desc.dimension = rd32(d, 0);
    desc.width = rd64(d, 16);
    desc.height = rd32(d, 24);
    desc.depth_or_array = rd16(d, 28);
    const std::uint32_t mip_levels = rd16(d, 30);
    desc.mips = mip_levels ? mip_levels : 1u;
    desc.element_bytes = info.bytes_per_block;
    desc.block = info.block_dim;
    desc.swizzle = layout_word & 0xffu;
    return recity::gfx10::tiled_texture_layout(desc, layout);
}

// Slot 2: GetResourceLayout(XG_RESOURCE_LAYOUT*). 0x1b38 bytes: a 0x18-byte header {SizeBytes, BaseAlignmentBytes,
// MipLevels, Planes}, then four 0x6c8-byte plane layouts (plane header 0x38 bytes with ArraySliceStride at +0x10,
// then fifteen 0x70-byte mip entries from offset 0x50). The layout is the measured linear one in
// xbox_texture_layout.h (256-byte rows, 512-aligned subresources, 64 KiB total); fields and offsets follow the Port of
// the Americas notes (abi_matrix 8.4) and the title's readers at game+0x979c75 and game+0x5121a5e. An unmodelled
// description zeroes the structure (the callers read it without checking the HRESULT) and returns E_NOTIMPL.
HRESULT __stdcall computer_slot2(void* self, void* layout_ptr) {
    if (!self || !layout_ptr) return E_POINTER;
    constexpr std::size_t kLayoutBytes = 0x1b38;
    constexpr std::size_t kPlane0 = 0x18;
    constexpr std::size_t kMip0 = 0x50;
    constexpr std::size_t kMipStride = 0x70;
    auto* b = static_cast<std::uint8_t*>(layout_ptr);
    std::memset(b, 0, kLayoutBytes);
    const auto put32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(b + at, &v, sizeof(v)); };
    const auto put64 = [&](std::size_t at, std::uint64_t v) { std::memcpy(b + at, &v, sizeof(v)); };
    const std::uint8_t* d = static_cast<Computer*>(self)->desc;
    rt::xbox_texture::LinearTexture texture;
    if (!resolve_linear(d, texture)) return kNotImpl;
    put64(0x00, texture.bytes);
    put64(0x08, rt::xbox_texture::total_size_alignment);
    put32(0x10, texture.mips);
    put32(0x14, 1);
    put32(kPlane0 + 0x00, 1);  // XG_PLANE_USAGE_DEFAULT
    put64(kPlane0 + 0x08, texture.bytes);
    put64(kPlane0 + 0x10, texture.array_slice_stride);
    put64(kPlane0 + 0x18, rt::xbox_texture::total_size_alignment);
    put32(kPlane0 + 0x20, texture.bytes_per_block);
    const std::uint32_t mips = texture.mips < 15 ? texture.mips : 15;
    for (std::uint32_t m = 0; m < mips; ++m) {
        rt::xbox_texture::SubresourceLayout sr;
        if (!rt::xbox_texture::subresource_layout(texture, m, sr)) break;  // plane 0: layer 0, mip m
        const std::size_t mo = kMip0 + m * kMipStride;
        put64(mo + 0x00, sr.size);
        put64(mo + 0x08, sr.offset);
        put64(mo + 0x10, sr.slice_pitch);
        put32(mo + 0x18, sr.pitch_pixels);
        put32(mo + 0x1c, sr.row_pitch);
        put32(mo + 0x20, rt::xbox_texture::row_pitch_alignment);
        put32(mo + 0x24, sr.padded_width_elements);
        put32(mo + 0x28, sr.rows);
        put32(mo + 0x2c, sr.depth);
        put32(mo + 0x30, sr.width_elements);
        put32(mo + 0x34, sr.rows);
        put32(mo + 0x38, sr.depth);
    }
    return S_OK;
}

// Slots 3-5: resource size, base alignment and mip offset of the modelled linear layout (measured in the Port of the
// Americas notes around the slot 2/6/8/9 consumers; each returns UINT64 directly).
std::uint64_t __stdcall computer_slot3(void* self) {
    rt::xbox_texture::LinearTexture texture;
    if (!self || !resolve_linear(static_cast<Computer*>(self)->desc, texture)) return 0;
    return texture.bytes;
}

std::uint64_t __stdcall computer_slot4(void* /*self*/) { return rt::xbox_texture::total_size_alignment; }

std::uint64_t __stdcall computer_slot5(void* self, std::uint32_t plane, std::uint32_t mip) {
    if (!self || plane != 0) return 0;
    rt::xbox_texture::LinearTexture texture;
    if (!resolve_linear(static_cast<Computer*>(self)->desc, texture) || mip >= texture.mips) return 0;
    rt::xbox_texture::SubresourceLayout sr;
    return rt::xbox_texture::subresource_layout(texture, mip, sr) ? sr.offset : 0;
}

// Slot 6: GetTexelElementOffsetBytes(plane, mip, x, y, z_or_slice, sample, &bit_offset) -> UINT64. The title adds the
// result to the locked texture base (Port of the Americas: exe+0x5151e7d); returning E_NOTIMPL's 0x80004001 was read
// as a ~2 GiB offset. Linear layout: subresource offset + y * row pitch + x * bytes per block (+ z * slice pitch for a
// volume); X is in elements (one 4x4 block per element for block formats).
std::uint64_t __stdcall computer_slot6(void* self, std::uint32_t plane, std::uint32_t mip, std::uint64_t x,
                                       std::uint32_t y, std::uint32_t z_or_slice, std::uint32_t /*sample*/,
                                       std::uint32_t* bit_offset) {
    if (bit_offset) *bit_offset = 0;
    if (!self || plane != 0) return 0;
    rt::xbox_texture::LinearTexture texture;
    if (!resolve_linear(static_cast<Computer*>(self)->desc, texture)) return 0;
    if (mip >= texture.mips) return 0;
    const std::uint32_t slice = texture.volume ? 0u : z_or_slice;
    if (slice >= texture.layers) return 0;
    rt::xbox_texture::SubresourceLayout sr;
    if (!rt::xbox_texture::subresource_layout(texture, slice * texture.mips + mip, sr)) return 0;
    std::uint64_t offset = sr.offset + std::uint64_t(y) * sr.row_pitch + x * texture.bytes_per_block;
    if (texture.volume) offset += std::uint64_t(z_or_slice) * sr.slice_pitch;
    return offset;
}

// Slot 8: linear subresource copy. Signature measured at game+0x16f71fb: (computer, dst, plane, subresource,
// src, src row pitch, src slice pitch). Rows are copied with the source row pitch (at most the layout's 256-byte
// aligned row) into the layout's padded rows at the subresource's 512-aligned offset.
HRESULT __stdcall computer_slot8(void* self, void* dst, std::uint32_t /*plane*/, std::uint32_t subresource,
                                 const void* src, std::uint32_t src_row_pitch, std::uint32_t src_slice_pitch) {
    if (!self || !dst || !src) return E_POINTER;
    const std::uint8_t* d = static_cast<Computer*>(self)->desc;
    if (rd32(d, 44) != rt::xbox_texture::linear_layout && rd32(d, 44) != 0) return kNotImpl;  // linear layout only
    if (!rt::xbox_texture::format_info(rd32(d, 32)).bytes_per_block) return kNotImpl;
    rt::xbox_texture::LinearTexture texture;
    if (!resolve_linear(d, texture)) return E_INVALIDARG;
    rt::xbox_texture::SubresourceLayout sr;
    if (!rt::xbox_texture::subresource_layout(texture, subresource, sr)) return E_INVALIDARG;
    const std::uint64_t source_row = src_row_pitch ? src_row_pitch : sr.row_pitch;
    const std::uint64_t source_slice = src_slice_pitch ? src_slice_pitch : source_row * sr.rows;
    const std::uint64_t copy_row = source_row < sr.row_pitch ? source_row : sr.row_pitch;
    auto* const out = static_cast<std::uint8_t*>(dst) + sr.offset;
    const auto* const in = static_cast<const std::uint8_t*>(src);
    for (std::uint32_t z = 0; z < sr.depth; ++z)
        for (std::uint32_t y = 0; y < sr.rows; ++y)
            std::memcpy(out + z * sr.slice_pitch + y * sr.row_pitch, in + z * source_slice + y * source_row,
                        static_cast<std::size_t>(copy_row));
    // The Vulkan device that placed a texture on these pages copies them into its VkImage again; the title uploads
    // into the pages before it creates the placed texture in one run and after it in another
    // (results/run-slot8-placement.err), so the device refreshes on bind and on every write here.
    if (const auto hook = rt::xg_xs::host_write_hook().load(std::memory_order_acquire))
        hook(dst, sr.offset, static_cast<std::uint32_t>(sr.size));
    return S_OK;
}

// Reads up to `bytes` from title memory, zeroing any part that is not committed and readable (xmem maps pages on
// first touch; the source of a lock read may have holes). Produces the bytes a mapped-page read would return.
void read_title_bytes(std::uint8_t* dst, const void* src, std::size_t bytes) {
    const auto start = reinterpret_cast<std::uintptr_t>(src);
    std::size_t done = 0;
    while (done < bytes) {
        MEMORY_BASIC_INFORMATION mbi{};
        const auto at = start + done;
        const std::size_t left = bytes - done;
        if (!VirtualQuery(reinterpret_cast<const void*>(at), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            std::memset(dst + done, 0, left);
            return;
        }
        const auto end = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        const std::size_t chunk = end > at ? static_cast<std::size_t>(std::min<std::uint64_t>(end - at, left)) : left;
        std::memcpy(dst + done, reinterpret_cast<const void*>(at), chunk);
        done += chunk;
    }
}

// Slot 9: CopyFromSubresource(dst, plane, subresource, unknown 0, texel base, dst row pitch, dst slice pitch).
// Copies one layout subresource out of the title's pages into the caller's buffer (row by row, up to the source
// layout row pitch), reading uncommitted pages as zero. Port of the Americas measured the two call sites at
// exe+0x140979e96/f57 (the title's lock/read path).
HRESULT __stdcall computer_slot9(void* self, void* dst, std::uint32_t plane, std::uint32_t subresource,
                                 std::uint32_t /*unknown*/, const void* base, std::uint32_t dst_row_pitch,
                                 std::uint32_t dst_slice_pitch) {
    constexpr HRESULT kFail = static_cast<HRESULT>(0x80004005);
    if (!self || !dst || !base || plane != 0) return kFail;
    rt::xbox_texture::LinearTexture texture;
    if (!resolve_linear(static_cast<Computer*>(self)->desc, texture)) return kFail;
    rt::xbox_texture::SubresourceLayout sr;
    if (!rt::xbox_texture::subresource_layout(texture, subresource, sr)) return kFail;
    const std::uint64_t out_row = dst_row_pitch ? dst_row_pitch : sr.row_pitch;
    const std::uint64_t out_slice = dst_slice_pitch ? dst_slice_pitch : out_row * sr.rows;
    const std::uint64_t copy_row = out_row < sr.row_pitch ? out_row : sr.row_pitch;
    auto* const out = static_cast<std::uint8_t*>(dst);
    const auto* const in = static_cast<const std::uint8_t*>(base) + sr.offset;
    for (std::uint32_t z = 0; z < sr.depth; ++z)
        for (std::uint32_t y = 0; y < sr.rows; ++y)
            read_title_bytes(out + z * out_slice + y * out_row, in + z * sr.slice_pitch + y * sr.row_pitch,
                             static_cast<std::size_t>(copy_row));
    return S_OK;
}

// D3D12_PACKED_MIP_INFO: two UINT8 fields, then the packed tile count and the start tile index (12 bytes); the
// caller's structure is 12 bytes, so the two fields must not be written as 32-bit words.
struct PackedMipInfo {
    std::uint8_t standard_mips;
    std::uint8_t packed_mips;
    std::uint8_t reserved[2];
    std::uint32_t packed_tiles;
    std::uint32_t packed_start;
};
static_assert(sizeof(PackedMipInfo) == 12, "D3D12_PACKED_MIP_INFO is 12 bytes");

// Slot 10: GetResourceTiling, in the D3D12 device method's shape with the computer standing in for the resource:
// (pNumTilesForEntireResource, pPackedMipDesc, pStandardTileShape, pNumSubresourceTilings, FirstSubresourceTilingToGet,
// pSubresourceTilings). The tile counts and order for the linear layout (0x100 or unset) come from
// recity::resource_tiling (64 KiB standard tile shapes, standard mips then each slice's packed tail,
// D3D12_PACKED_TILE = 0xffffffff), the same model the layer's own D3D12 device reports. Tiled layouts (0x102
// SW_256B_D, 0x105 SW_4KB_S, 0x10a SW_64KB_D) use the console GFX10 layout in runtime/src/gfx10_texture_layout.h:
// the mip tail at offset 0, mips smallest first, slice-major arrays, thick 3D blocks, start tile indices in 64 KiB
// units and D3D12_PACKED_TILE for packed mips. A description outside either model is refused without writing
// (E_NOTIMPL); the title's caller reads zero-initialised outputs in that case.
HRESULT __stdcall computer_slot10(void* self, std::uint32_t* num_tiles, void* packed_mip_desc, void* standard_tile_shape,
                                  std::uint32_t* num_subresource_tilings, std::uint32_t first_subresource,
                                  void* subresource_tilings) {
    if (!self) return E_POINTER;
    const std::uint8_t* d = static_cast<Computer*>(self)->desc;
    recity::ResourceTiling tiling;
    if (tiled_layout_word(rd32(d, 44))) {
        recity::gfx10::TiledTextureLayout layout;
        if (!resolve_tiled(d, layout)) return kNotImpl;
        recity::gfx10::TiledResourceTiling produced;
        if (!recity::gfx10::tiled_resource_tiling(layout, produced)) return kNotImpl;
        tiling.total_tiles = produced.total_tiles;
        tiling.standard_mips = produced.packed.standard_mips;
        tiling.packed_mips = produced.packed.packed_mips;
        tiling.packed_tiles = produced.packed.packed_tiles;
        tiling.packed_start = produced.packed.packed_start;
        tiling.shape = {produced.shape[0], produced.shape[1], produced.shape[2]};
        tiling.subresources.reserve(produced.subresources.size());
        for (const auto& entry : produced.subresources)
            tiling.subresources.push_back({entry.width, entry.height, entry.depth, entry.start});
    } else {
        if (rd32(d, 44) != rt::xbox_texture::linear_layout && rd32(d, 44) != 0) return kNotImpl;
        rt::xbox_texture::LinearTexture texture;
        if (!resolve_linear(d, texture)) return kNotImpl;
        recity::TilingDesc desc;
        desc.kind = texture.volume ? recity::TiledKind::texture3d : recity::TiledKind::texture2d;
        desc.width = texture.width;
        desc.height = static_cast<std::uint32_t>(texture.height);
        desc.depth_or_layers = texture.volume ? static_cast<std::uint32_t>(texture.depth) : texture.layers;
        desc.mips = texture.mips;
        desc.element_bytes = texture.bytes_per_block;
        desc.block = texture.block_dim;
        if (!recity::resource_tiling(desc, tiling)) return kNotImpl;
    }
    if (num_tiles) *num_tiles = tiling.total_tiles;
    if (packed_mip_desc) {
        const PackedMipInfo info{static_cast<std::uint8_t>(tiling.standard_mips),
                                 static_cast<std::uint8_t>(tiling.packed_mips), {}, tiling.packed_tiles,
                                 tiling.packed_start};
        std::memcpy(packed_mip_desc, &info, sizeof(info));
    }
    if (standard_tile_shape) {
        std::uint32_t shape[3] = {tiling.shape.width, tiling.shape.height, tiling.shape.depth};
        std::memcpy(standard_tile_shape, shape, sizeof(shape));
    }
    if (num_subresource_tilings) {
        const std::uint32_t have = static_cast<std::uint32_t>(tiling.subresources.size());
        const std::uint32_t avail = first_subresource < have ? have - first_subresource : 0;
        const std::uint32_t n = *num_subresource_tilings < avail ? *num_subresource_tilings : avail;
        auto* out = static_cast<std::uint8_t*>(subresource_tilings);
        for (std::uint32_t i = 0; out && i < n; ++i) {
            const recity::SubresourceTiling& t = tiling.subresources[first_subresource + i];
            std::uint8_t* slot = out + std::size_t(i) * 12;
            const std::uint32_t width = t.width;
            const std::uint16_t height = static_cast<std::uint16_t>(t.height);
            const std::uint16_t depth = static_cast<std::uint16_t>(t.depth);
            const std::uint32_t start = t.start;
            std::memcpy(slot + 0, &width, 4);
            std::memcpy(slot + 4, &height, 2);
            std::memcpy(slot + 6, &depth, 2);
            std::memcpy(slot + 8, &start, 4);
        }
        *num_subresource_tilings = n;
    }
    return S_OK;
}

template <size_t... Slot>
constexpr auto make_vtable(std::index_sequence<Slot...>) {
    return std::array<void*, sizeof...(Slot)>{
        (Slot == 0   ? reinterpret_cast<void*>(&computer_add_ref)
         : Slot == 1 ? reinterpret_cast<void*>(&computer_release)
         : Slot == 2 ? reinterpret_cast<void*>(&computer_slot2)
         : Slot == 3 ? reinterpret_cast<void*>(&computer_slot3)
         : Slot == 4 ? reinterpret_cast<void*>(&computer_slot4)
         : Slot == 5 ? reinterpret_cast<void*>(&computer_slot5)
         : Slot == 6 ? reinterpret_cast<void*>(&computer_slot6)
         : Slot == 8 ? reinterpret_cast<void*>(&computer_slot8)
         : Slot == 9 ? reinterpret_cast<void*>(&computer_slot9)
         : Slot == 10 ? reinterpret_cast<void*>(&computer_slot10)
                     : reinterpret_cast<void*>(&computer_slot<Slot>))...};
}

const auto kVtable = make_vtable(std::make_index_sequence<kSlots>{});
Computer g_computer{kVtable.data()};

HRESULT __stdcall XGCreateTextureComputer(const void* desc, void** out) {
    if (!out) return E_POINTER;
    if (desc) std::memcpy(g_computer.desc, desc, sizeof(g_computer.desc));
    else std::memset(g_computer.desc, 0, sizeof(g_computer.desc));
    *out = &g_computer;
    return S_OK;
}

HRESULT __stdcall XGSuggestSwizzleMode(const void* /*desc*/, uint32_t /*flags*/, uint32_t* mode) {
    if (!mode) return E_POINTER;
    // Encoding measured in the game helper (game+0x4ecc9a1): it writes 0x100 | mode when it chooses a mode itself
    // (0x100 linear, 0x102 and 0x10a for the tiled cases) and passes &field as this out pointer when it leaves the
    // choice to xg_xs. We only model the linear layout: mode 0.
    *mode = 0x100u;
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true, std::memory_order_relaxed))
        std::fprintf(stderr, "[rt] xg_xs: XGSuggestSwizzleMode suggests linear mode 0x100 (caller %s)\n",
                     rt::shims::module_offset(reinterpret_cast<uint64_t>(_ReturnAddress())).c_str());
    return S_OK;
}

}  // namespace

SHIM_TABLE(xg_xs,
    {"xg_xs.dll", "XGCreateTextureComputer", reinterpret_cast<void*>(&XGCreateTextureComputer)},
    {"xg_xs.dll", "XGSuggestSwizzleMode", reinterpret_cast<void*>(&XGSuggestSwizzleMode)},
);
