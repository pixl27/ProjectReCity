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
// The runtime models the console tiled texture layouts for slot 10 (GetResourceTiling), from
// runtime/src/gfx10_texture_layout.h:
// - XGSuggestSwizzleMode still returns E_NOTIMPL and writes nothing, so the field keeps the 0 the caller put there.
//   A description's layout word may already be tiled: the helper writes 0x100 | mode itself when it picks one
//   (0x102 SW_256B_D, 0x105 SW_4KB_S, 0x10a SW_64KB_D).
// - XGCreateTextureComputer answers S_OK and keeps the 56-byte description in the computer object. Two measured
//   callers check the HRESULT and take a failure path on error; with S_OK they use the computer, and the two that
//   ignore it already called through *out. COM says *out is null on failure; this breaks that on purpose, because
//   the measured callers need it.
// - Slot 10 (GetResourceTiling, in the D3D12 device method's shape with the computer standing in for the resource)
//   answers a tiled layout with the console GFX10 order: the packed mip tail sits at offset 0 and the standard mips
//   follow smallest first with mip 0 last, arrays are slice-major and 3D blocks are thick. Each standard mip
//   reports its start tile index in 64 KiB units (the title's streamer turns StartTileIndexInOverallResource << 16
//   into the mip's file-virtual offset) and its tile count; packed mips report D3D12_PACKED_TILE; the standard tile
//   shape is in texels only when a tile block fills a 64 KiB tile (all zeros otherwise). The linear layout (0x100
//   or unset) and every other layout description is refused without writing (E_NOTIMPL); the title's caller reads
//   zero-initialised outputs then.
// - Slot 0 and slot 1 count nothing (the computer is one static object). Every other slot except 10, up to kSlots,
//   prints its index and caller once and returns E_NOTIMPL without writing its arguments, so a caller's own
//   zero-filled outputs stay zero and a stack structure the caller did not fill stays as it was.
// Hypothesis, not measured: slots 0 and 1 being AddRef and Release; the meaning of slots 2 and 8; that callers
// reach no slot above kSlots - 1 (the computer is also stored in an object at one site and may be called later).
#include <windows.h>
#include <intrin.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "../src/gfx10_texture_layout.h"
#include "shims.h"

namespace {

constexpr HRESULT kNotImpl = static_cast<HRESULT>(rt::shims::kENotImpl);
constexpr size_t kSlots = 32;

// Prints once per entry point; `slot` is the vtable index for a computer method, or -1 for an export.
void warn_once(std::atomic<bool>& warned, const char* what, int slot, const void* caller) {
    if (warned.exchange(true, std::memory_order_relaxed)) return;
    char name[64];
    if (slot < 0) std::snprintf(name, sizeof(name), "%s", what);
    else std::snprintf(name, sizeof(name), "%s%d", what, slot);
    std::fprintf(stderr, "[rt] xg_xs: %s: not modelled; E_NOTIMPL (caller %s, logged once)\n", name,
                 rt::shims::module_offset(reinterpret_cast<uint64_t>(caller)).c_str());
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
    std::uint8_t desc[56];  // the 56-byte XG_RESOURCE_DESC the computer was made for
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

struct FormatInfo {
    std::uint32_t bytes_per_block = 0;  // 0: not modelled
    std::uint32_t block_dim = 1;        // 4 for block-compressed formats
};

// DXGI format families as the console layout uses them (bytes per texel, or per 4x4 block of a block format).
FormatInfo format_info(std::uint32_t format) {
    switch (format) {
        case 1: case 2: case 3: case 4: return {16, 1};
        case 5: case 6: case 7: case 8: return {12, 1};
        case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17: case 18: case 19:
        case 20: case 21: case 22: return {8, 1};
        case 23: case 24: case 25: case 26: case 27: case 28: case 29: case 30: case 31: case 32: case 33:
        case 34: case 35: case 36: case 37: case 38: case 39: case 40: case 41: case 42: case 43: case 44:
        case 45: case 46: case 47: case 67: case 87: case 88: case 90: case 91: case 92: case 93: return {4, 1};
        case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: case 56: case 57: case 58:
        case 59: case 85: case 86: case 115: return {2, 1};
        case 60: case 61: case 62: case 63: case 64: case 65: return {1, 1};
        case 70: case 71: case 72: case 79: case 80: case 81: return {8, 4};
        case 73: case 74: case 75: case 76: case 77: case 78: case 82: case 83: case 84: case 94: case 95:
        case 96: case 97: case 98: case 99: return {16, 4};
        default: return {0, 1};
    }
}

// The console's tiled layout words: 0x100 | swizzle for the three swizzles the description helper picks when it
// chooses a tiled mode (0x102 SW_256B_D, 0x105 SW_4KB_S, 0x10a SW_64KB_D).
bool tiled_layout_word(std::uint32_t layout) {
    if ((layout & 0xff00u) != 0x100u) return false;
    const std::uint32_t swizzle = layout & 0xffu;
    return swizzle == 2 || swizzle == 5 || swizzle == 10;
}

// Resolve the 56-byte description for a tiled layout. Samples are not modelled (SampleCount must be 0 or 1), and
// tiled_texture_layout refuses element sizes, dimensions and mip counts it cannot place. An unset mip count is
// treated as one, as the reference texture computer does.
bool resolve_tiled(const std::uint8_t* d, recity::gfx10::TiledTextureLayout& layout) {
    const std::uint32_t layout_word = rd32(d, 44);
    if (!tiled_layout_word(layout_word)) return false;
    if (rd32(d, 36) > 1) return false;  // SampleCount
    const FormatInfo info = format_info(rd32(d, 32));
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

// Slot 10: GetResourceTiling, in the D3D12 device method's shape with the computer standing in for the resource:
// (pNumTilesForEntireResource, pPackedMipDesc, pStandardTileShape, pNumSubresourceTilings, FirstSubresourceTilingToGet,
// pSubresourceTilings). A tiled layout is answered from the console GFX10 layout model; anything else is refused
// without writing (E_NOTIMPL), leaving the caller's zero-initialised outputs as they were.
HRESULT __stdcall computer_slot10(void* self, std::uint32_t* num_tiles, void* packed_mip_desc,
                                  void* standard_tile_shape, std::uint32_t* num_subresource_tilings,
                                  std::uint32_t first_subresource, void* subresource_tilings) {
    if (!self) return E_POINTER;
    const std::uint8_t* d = static_cast<Computer*>(self)->desc;
    recity::gfx10::TiledTextureLayout layout;
    if (!resolve_tiled(d, layout)) return kNotImpl;
    recity::gfx10::TiledResourceTiling tiling;
    if (!recity::gfx10::tiled_resource_tiling(layout, tiling)) return kNotImpl;
    if (num_tiles) *num_tiles = tiling.total_tiles;
    if (packed_mip_desc) {
        std::uint32_t fields[4] = {tiling.packed.standard_mips, tiling.packed.packed_mips,
                                   tiling.packed.packed_tiles, tiling.packed.packed_start};
        std::memcpy(packed_mip_desc, fields, sizeof(fields));
    }
    if (standard_tile_shape) {
        std::uint32_t shape[3] = {tiling.shape[0], tiling.shape[1], tiling.shape[2]};
        std::memcpy(standard_tile_shape, shape, sizeof(shape));
    }
    if (num_subresource_tilings) {
        const std::uint32_t have = static_cast<std::uint32_t>(tiling.subresources.size());
        const std::uint32_t avail = first_subresource < have ? have - first_subresource : 0;
        const std::uint32_t n = *num_subresource_tilings < avail ? *num_subresource_tilings : avail;
        auto* out = static_cast<std::uint8_t*>(subresource_tilings);
        for (std::uint32_t i = 0; out && i < n; ++i) {
            const recity::gfx10::TiledSubresource& t = tiling.subresources[first_subresource + i];
            std::uint8_t* slot = out + std::size_t(i) * 12;
            std::memcpy(slot + 0, &t.width, 4);
            std::memcpy(slot + 4, &t.height, 2);
            std::memcpy(slot + 6, &t.depth, 2);
            std::memcpy(slot + 8, &t.start, 4);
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
         : Slot == 10 ? reinterpret_cast<void*>(&computer_slot10)
                      : reinterpret_cast<void*>(&computer_slot<Slot>))...};
}

const auto kVtable = make_vtable(std::make_index_sequence<kSlots>{});
Computer* g_computer = nullptr;

HRESULT __stdcall XGCreateTextureComputer(const void* desc, void** out) {
    if (!out) return E_POINTER;
    if (!g_computer) {
        g_computer = static_cast<Computer*>(std::calloc(1, sizeof(Computer)));
        if (!g_computer) return E_OUTOFMEMORY;
        g_computer->vtable = kVtable.data();
    }
    if (desc) std::memcpy(g_computer->desc, desc, sizeof(g_computer->desc));
    else std::memset(g_computer->desc, 0, sizeof(g_computer->desc));
    *out = g_computer;
    return S_OK;
}

HRESULT __stdcall XGSuggestSwizzleMode(const void* /*desc*/, uint32_t /*flags*/, uint32_t* /*mode*/) {
    static std::atomic<bool> warned{false};
    warn_once(warned, "XGSuggestSwizzleMode", -1, _ReturnAddress());
    return kNotImpl;
}

}  // namespace

SHIM_TABLE(xg_xs,
    {"xg_xs.dll", "XGCreateTextureComputer", reinterpret_cast<void*>(&XGCreateTextureComputer)},
    {"xg_xs.dll", "XGSuggestSwizzleMode", reinterpret_cast<void*>(&XGSuggestSwizzleMode)},
);
