#pragma once

// The console's tiled (GFX10 / addrlib) texture layouts and how XGTextureAddressComputer::GetResourceTiling (xg_xs
// slot 10) reports them. No Windows or Vulkan dependency.
//
// Facts this model rests on (docs/textures.md, docs/textures_arrays.md; Port of the Americas notes, abi_matrix
// 8.30):
// - Tiles are 256 B (SW_256B_D), 4 KiB (SW_4KB_S) or 64 KiB (SW_64KB_D). A tile block's dimensions in elements
//   follow from the tile size and the element size: 64 KiB gives 256x256x1 for 1 B elements down to 64x64x1 for
//   16 B, and 3D modes build 1 KiB micro blocks over depth slices ("thick" blocks; 4 KiB gives 8x8x8 for 8 B
//   elements). Block-compressed formats count a 4x4 block as one element.
// - Mips of one array slice (one slab of a thick 3D layout) are stored smallest first: the packed mip tail at
//   offset 0, mip 0 last. The tail starts at the first mip whose padded element width is at most half a tile
//   block and height at most a tile block, among the last max_in_tail mips (12 for 64 KiB, 8 for 4 KiB, none for
//   256 B). Arrays are slice-major, like the placed resource (the TTPF file is mip-major and the title re-lays it
//   when streaming).
// - GetResourceTiling reports per subresource (D3D12 order, mip + slice * mips) the start tile index in 64 KiB
//   units (the title's streamer turns StartTileIndexInOverallResource << 16 into the mip's file-virtual offset),
//   the mip's tile count (packed mips report D3D12_PACKED_TILE = 0xffffffff), and the standard tile shape in
//   texels when a tile block fills a 64 KiB tile (all zeros otherwise).
// Two layouts were checked against the real TTPF chunks (Port of the Americas, xg_tiling_test): a 1024x1024 BC5
// 9-mip SW_64KB_D texture reports tile starts 6, 2, 1 for mips 0..2 (16, 4, 1 tiles; 3 standard, 6 packed mips,
// 1 packed tile) and a 512x512x32 BC7 10-mip array puts slice 21 mip 0 at tile 128 (slice stride 6 tiles).

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace recity::gfx10 {

inline constexpr std::uint32_t tiled_tile_bytes = 65536;
inline constexpr std::uint32_t tiled_packed_tile = 0xffffffffu;
inline constexpr std::uint32_t tiled_max_mips = 16;

// XG_RESOURCE_DESC fields that pick a tiled layout. Samples are not modelled (the caller refuses any but 1).
struct TiledLayoutDesc {
    std::uint32_t dimension = 0;       // console XG dimension: 2 = 1D, 3 = 2D, 4 = 3D
    std::uint64_t width = 0;           // texels
    std::uint32_t height = 0;          // texels
    std::uint32_t depth_or_array = 0;  // array slices for 1D/2D, depth for 3D
    std::uint32_t mips = 0;
    std::uint32_t element_bytes = 0;   // bytes per texel, or per 4x4 block of a block-compressed format
    std::uint32_t block = 1;           // texels per element side: 1, or 4 for block compression
    std::uint32_t swizzle = 0;         // layout word low byte: 2 = 256B_D, 5 = 4KB_S, 10 = 64KB_D
};

// One standard (non-tail) mip inside its slice, in elements (a 4x4 block for block-compressed formats).
struct TiledMipLayout {
    std::uint64_t offset = 0;      // bytes from the start of the slice
    std::uint32_t pitch = 0;       // elements per row, padded to the tile block
    std::uint32_t rows = 0;        // element rows, padded to the tile block
    std::uint32_t depth_pitch = 0; // padded depth elements (thick 3D) or 1
};

struct TiledTextureLayout {
    std::uint32_t swizzle = 0;
    std::uint32_t element_bytes = 0;
    std::uint32_t block_dim = 1;         // texels per element side
    std::uint32_t block[3] = {1, 1, 1};  // tile block dimensions in elements
    bool thick = false;                  // a tile block spans block[2] depth slices (3D 4KB_S / 64KB_D)
    std::uint32_t slices = 0;            // array slices, or depth slabs of a thick 3D layout
    std::uint32_t mips = 0;
    std::uint32_t first_tail_mip = 0;    // first packed mip; mips when there is no packed tail
    std::uint64_t slice_size = 0;        // bytes of one slice's (slab's) mip chain
    std::uint64_t size = 0;              // bytes of the whole resource
    std::vector<TiledMipLayout> standard_mips;  // mips [0, first_tail_mip), mip 0 last in memory
};

namespace layout_detail {

inline constexpr std::uint64_t div_ceil(std::uint64_t value, std::uint64_t by) {
    return (value + by - 1) / by;
}

inline constexpr std::uint64_t round_up(std::uint64_t value, std::uint64_t by) {
    return div_ceil(value, by) * by;
}

// Elements along one side of mip `mip`, as data and copies see it.
inline constexpr std::uint64_t mip_dim(std::uint64_t texels, std::uint32_t mip, std::uint32_t block) {
    const std::uint64_t shifted = texels >> mip;
    return div_ceil(shifted ? shifted : 1, block);
}

// Elements along one side for placement: addrlib halves mip 0's elements rounding up.
inline constexpr std::uint64_t padded_dim(std::uint64_t texels, std::uint32_t mip, std::uint32_t block) {
    return div_ceil(div_ceil(texels ? texels : 1, block), std::uint64_t{1} << mip);
}

}  // namespace layout_detail

// Resolve a description to the console's tiled layout. False for an unmodelled swizzle, element size, dimension
// (a 1D texture with height != 1, a 3D texture with 256B_D), or mip count.
inline bool tiled_texture_layout(const TiledLayoutDesc& desc, TiledTextureLayout& out) {
    out = {};
    if (desc.swizzle != 2 && desc.swizzle != 5 && desc.swizzle != 10) return false;
    if (desc.element_bytes != 1 && desc.element_bytes != 2 && desc.element_bytes != 4 && desc.element_bytes != 8 &&
        desc.element_bytes != 16)
        return false;
    if (desc.block != 1 && desc.block != 4) return false;
    if (desc.dimension < 2 || desc.dimension > 4) return false;
    if (desc.width == 0 || desc.width > 0xffffffffull || desc.height == 0 || desc.depth_or_array == 0) return false;
    if (desc.dimension == 2 && desc.height != 1) return false;
    if (desc.dimension == 4 && desc.swizzle == 2) return false;  // 256B modes tile 1D and 2D only
    const std::uint64_t largest =
        std::max(std::max(desc.width, std::uint64_t{desc.height}),
                 desc.dimension == 4 ? std::uint64_t{desc.depth_or_array} : std::uint64_t{0});
    const std::uint32_t levels = std::bit_width(largest);
    if (desc.mips == 0 || desc.mips > tiled_max_mips || desc.mips > levels) return false;

    const std::uint32_t element_log2 = std::countr_zero(desc.element_bytes);
    const std::uint32_t block_log2 = desc.swizzle == 2 ? 8u : (desc.swizzle == 5 ? 12u : 16u);
    const std::uint64_t block_bytes = std::uint64_t{1} << block_log2;
    const bool three_d = desc.dimension == 4;
    const bool thick = three_d;
    std::uint32_t block[3] = {1, 1, 1};
    if (thick) {
        constexpr std::uint32_t kBlock1KB3D[5][3] = {{16, 8, 8}, {8, 8, 8}, {8, 8, 4}, {8, 4, 4}, {4, 4, 4}};
        const std::uint32_t amp = (block_log2 - 10) / 3;
        const std::uint32_t rest = (block_log2 - 10) % 3;
        block[0] = kBlock1KB3D[element_log2][0] << amp;
        block[1] = kBlock1KB3D[element_log2][1] << (amp + rest / 2);
        block[2] = kBlock1KB3D[element_log2][2] << (amp + (rest ? 1u : 0u));
    } else {
        const std::uint32_t elements_log2 = block_log2 - element_log2;
        const std::uint32_t width_bits = (elements_log2 + 1) / 2;
        block[0] = 1u << width_bits;
        block[1] = 1u << (elements_log2 - width_bits);
    }

    const std::uint32_t mips = desc.mips;
    const std::uint64_t slice_count =
        layout_detail::round_up(desc.depth_or_array, block[2]);
    if (slice_count > 0xffffffffull) return false;
    const auto width_of = [&](std::uint32_t mip) {
        return static_cast<std::uint32_t>(layout_detail::mip_dim(desc.width, mip, desc.block));
    };
    const auto height_of = [&](std::uint32_t mip) {
        return static_cast<std::uint32_t>(layout_detail::mip_dim(desc.height, mip, desc.block));
    };
    const auto mip_depth = [&](std::uint32_t mip) {
        return thick ? static_cast<std::uint32_t>(layout_detail::padded_dim(desc.depth_or_array, mip, 1)) : 1u;
    };

    constexpr auto max_u64 = std::numeric_limits<std::uint64_t>::max();
    const auto multiply = [](std::uint64_t a, std::uint64_t b, std::uint64_t& product) {
        if (a && b > max_u64 / a) return false;
        product = a * b;
        return true;
    };
    std::vector<TiledMipLayout> standard;
    standard.reserve(mips);
    std::uint32_t first_tail = mips;
    std::uint64_t slice_size = 0;
    if (mips == 1) {
        const std::uint32_t pitch = static_cast<std::uint32_t>(layout_detail::round_up(width_of(0), block[0]));
        const std::uint32_t rows = static_cast<std::uint32_t>(layout_detail::round_up(height_of(0), block[1]));
        TiledMipLayout mip;
        mip.pitch = pitch;
        mip.rows = rows;
        mip.depth_pitch = three_d ? static_cast<std::uint32_t>(slice_count) : 1u;
        standard.push_back(mip);
        std::uint64_t one = 0;
        if (!multiply(std::uint64_t(pitch) * rows, desc.element_bytes, one)) return false;
        slice_size = one;
    } else {
        std::uint32_t tail_max[3] = {block[0], block[1], block[2]};
        if (thick) {
            switch (block_log2 % 3) {
                case 0: tail_max[1] >>= 1; break;
                case 1: tail_max[0] >>= 1; break;
                default: tail_max[2] >>= 1; break;
            }
        } else {
            tail_max[0] >>= 1;
        }
        const std::uint32_t effective = thick ? block_log2 - (block_log2 - 8) / 3 : block_log2;
        const std::uint32_t max_in_tail =
            effective == 8 ? 0u : (effective <= 11 ? 1u + (1u << (effective - 9)) : effective - 4);
        std::vector<std::uint64_t> sizes;
        sizes.reserve(mips);
        for (std::uint32_t i = 0; i < mips; ++i) {
            const std::uint64_t w = layout_detail::padded_dim(desc.width, i, desc.block);
            const std::uint64_t h = layout_detail::padded_dim(desc.height, i, desc.block);
            if (w <= tail_max[0] && h <= tail_max[1] && mips - i <= max_in_tail) {
                first_tail = i;
                slice_size += block_bytes / block[2];
                break;
            }
            const std::uint64_t pitch = layout_detail::round_up(w, block[0]);
            const std::uint64_t rows = layout_detail::round_up(h, block[1]);
            const std::uint64_t depth = layout_detail::round_up(mip_depth(i), block[2]);
            if (pitch > 0xffffffffull || rows > 0xffffffffull || depth > 0xffffffffull) return false;
            std::uint64_t one = 0;
            if (!multiply(pitch, rows, one) || !multiply(one, desc.element_bytes, one)) return false;
            if (slice_size > max_u64 - one) return false;
            slice_size += one;
            std::uint64_t slabbed = 0;
            if (!multiply(one, block[2], slabbed)) return false;
            sizes.push_back(slabbed);
            TiledMipLayout mip;
            mip.pitch = static_cast<std::uint32_t>(pitch);
            mip.rows = static_cast<std::uint32_t>(rows);
            mip.depth_pitch = three_d ? static_cast<std::uint32_t>(depth) : 1u;
            standard.push_back(mip);
        }
        std::uint64_t offset = first_tail < mips ? block_bytes : 0;
        for (std::uint32_t i = first_tail; i-- > 0;) {
            standard[i].offset = offset;
            if (offset > max_u64 - sizes[i]) return false;
            offset += sizes[i];
        }
    }
    const std::uint64_t slab = thick ? block[2] : 1;
    if (!multiply(slice_size, slab, slice_size)) return false;
    const std::uint32_t slices = static_cast<std::uint32_t>(slice_count / block[2]);
    if (!slices) return false;
    std::uint64_t size = 0;
    if (!multiply(slice_size, slices, size)) return false;

    out.swizzle = desc.swizzle;
    out.element_bytes = desc.element_bytes;
    out.block_dim = desc.block;
    out.block[0] = block[0];
    out.block[1] = block[1];
    out.block[2] = block[2];
    out.thick = thick;
    out.slices = slices;
    out.mips = mips;
    out.first_tail_mip = first_tail;
    out.slice_size = slice_size;
    out.size = size;
    out.standard_mips = std::move(standard);
    return true;
}

struct TiledPackedMipInfo {
    std::uint32_t standard_mips = 0;
    std::uint32_t packed_mips = 0;
    std::uint32_t packed_tiles = 0;
    std::uint32_t packed_start = 0;  // the first packed tile of slice 0 (always 0: the tail sits at offset 0)
};

struct TiledSubresource {
    std::uint32_t width = 0;   // tiles along x, or the tile count in width when the tile shape does not fit
    std::uint16_t height = 0;
    std::uint16_t depth = 0;
    std::uint32_t start = 0;   // 64 KiB tile index in the overall resource; tiled_packed_tile for a packed mip
};

struct TiledResourceTiling {
    std::uint32_t total_tiles = 0;
    TiledPackedMipInfo packed;
    std::uint32_t shape[3] = {0, 0, 0};  // standard tile shape in texels; all zero unless a tile block is 64 KiB
    std::vector<TiledSubresource> subresources;  // D3D12 order: mip + slice * mips
};

// The console's GetResourceTiling answer for a tiled layout: 64 KiB tiles, mips smallest first within a slice,
// the packed tail at tile 0. False when the layout or a count overflows the reported fields, and for a multi-mip
// thick 3D layout spanning several depth slabs (its mip chain is split across slabs, a mapping not modelled yet).
// A single-mip thick 3D layout across slabs is reported as the whole resource's tiles.
inline bool tiled_resource_tiling(const TiledTextureLayout& layout, TiledResourceTiling& out) {
    out = {};
    const std::uint32_t mips = layout.mips;
    const std::uint32_t standard = std::min(layout.first_tail_mip, mips);
    if (!layout.element_bytes || !layout.mips || !layout.slices || layout.standard_mips.size() < standard)
        return false;
    if (!layout.block[0] || !layout.block[1] || !layout.block[2]) return false;
    if (layout.thick && layout.slices > 1 && mips > 1) return false;  // multi-slab thick mips not modelled
    const std::uint32_t slices = layout.thick ? 1u : layout.slices;  // a 3D volume is one subresource per mip
    const std::uint64_t slice_bytes = layout.thick ? layout.size : layout.slice_size;
    const bool tile_blocks =
        std::uint64_t(layout.block[0]) * layout.block[1] * layout.block[2] * layout.element_bytes ==
        tiled_tile_bytes;
    const auto div_up = [](std::uint64_t value, std::uint64_t by) { return value ? 1 + (value - 1) / by : 0; };
    const std::uint64_t tail_bytes =
        standard == mips ? 0 : (standard == 0 ? slice_bytes : layout.standard_mips[standard - 1].offset);
    const std::uint64_t total = div_up(layout.size, tiled_tile_bytes);
    const std::uint64_t packed_tiles = div_up(tail_bytes, tiled_tile_bytes);
    if (total > 0xffffffffull || packed_tiles > 0xffffffffull) return false;
    out.total_tiles = static_cast<std::uint32_t>(total);
    out.packed.standard_mips = standard;
    out.packed.packed_mips = mips - standard;
    out.packed.packed_tiles = static_cast<std::uint32_t>(packed_tiles);
    out.packed.packed_start = 0;
    if (tile_blocks) {
        const std::uint64_t w = std::uint64_t(layout.block[0]) * layout.block_dim;
        const std::uint64_t h = std::uint64_t(layout.block[1]) * layout.block_dim;
        if (w > 0xffffffffull) return false;
        out.shape[0] = static_cast<std::uint32_t>(w);
        out.shape[1] = static_cast<std::uint32_t>(h);
        out.shape[2] = layout.block[2];
    }
    const std::uint64_t count = std::uint64_t(slices) * mips;
    if (count > 0x10000000ull) return false;
    out.subresources.reserve(static_cast<std::size_t>(count));
    for (std::uint32_t slice = 0; slice < slices; ++slice) {
        for (std::uint32_t mip = 0; mip < mips; ++mip) {
            TiledSubresource t;
            if (mip >= standard) {
                t.start = tiled_packed_tile;
                out.subresources.push_back(t);
                continue;
            }
            const TiledMipLayout& mm = layout.standard_mips[mip];
            const std::uint64_t end = mip == 0 ? slice_bytes : layout.standard_mips[mip - 1].offset;
            if (end < mm.offset || slice_bytes > 0xffffffffull * std::uint64_t{tiled_tile_bytes}) return false;
            const std::uint64_t start = std::uint64_t(slice) * slice_bytes + mm.offset;
            const std::uint64_t start_tile = start / tiled_tile_bytes;
            const std::uint64_t tiles = div_up(end - mm.offset, tiled_tile_bytes);
            if (start_tile > 0xffffffffull || tiles > 0xffffffffull) return false;
            const std::uint64_t tw = div_up(mm.pitch, layout.block[0]);
            const std::uint64_t th = div_up(mm.rows, layout.block[1]);
            const std::uint64_t td = layout.thick ? div_up(mm.depth_pitch, layout.block[2]) : 1;
            if (tile_blocks && tw && th && td && tw <= 0xffffffffull && th <= 0xffffull && td <= 0xffffull &&
                tw * th * td == tiles) {
                t.width = static_cast<std::uint32_t>(tw);
                t.height = static_cast<std::uint16_t>(th);
                t.depth = static_cast<std::uint16_t>(td);
            } else {
                t.width = static_cast<std::uint32_t>(tiles);
                t.height = 1;
                t.depth = 1;
            }
            t.start = static_cast<std::uint32_t>(start_tile);
            out.subresources.push_back(t);
        }
    }
    return true;
}

}  // namespace recity::gfx10
