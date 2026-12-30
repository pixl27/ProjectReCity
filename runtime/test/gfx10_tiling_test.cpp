#include "../src/gfx10_texture_layout.h"
#include "../src/gfx10_tiling.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

#define CHECK(condition) do {                                      \
    if (!(condition)) {                                            \
        std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); \
        return 1;                                                  \
    }                                                              \
} while (0)

using recity::gfx10::TileMode;
using recity::gfx10::TiledSurface2D;

int check_surface(TileMode mode, std::size_t bpe, std::size_t width, std::size_t height) {
    TiledSurface2D surface;
    CHECK(TiledSurface2D::make(mode, bpe, width, height, surface));
    const auto bw = surface.tile_width(), bh = surface.tile_height();
    const auto pw = (width + bw - 1) / bw * bw, ph = (height + bh - 1) / bh * bh;
    CHECK(surface.tiled_size() == pw * ph * bpe);
    TiledSurface2D padded;
    CHECK(TiledSurface2D::make(mode, bpe, pw, ph, padded));
    std::vector<bool> seen(surface.tiled_size());
    for (std::size_t y = 0; y < ph; ++y) {
        for (std::size_t x = 0; x < pw; ++x) {
            std::size_t offset;
            CHECK(padded.element_offset(x, y, offset));
            CHECK(offset % bpe == 0 && offset <= seen.size() - bpe);
            for (std::size_t byte = 0; byte < bpe; ++byte) {
                CHECK(!seen[offset + byte]);
                seen[offset + byte] = true;
            }
        }
    }
    CHECK(std::all_of(seen.begin(), seen.end(), [](bool value) { return value; }));

    const std::size_t row_bytes = width * bpe;
    for (const auto pitch : {row_bytes, row_bytes + 13}) {
        const std::size_t linear_size = (height - 1) * pitch + row_bytes;
        std::vector<std::byte> linear(linear_size), tiled(surface.tiled_size(), std::byte{0xcc});
        for (std::size_t i = 0; i < linear.size(); ++i) linear[i] = std::byte((i * 37 + i / 251) & 255);
        std::vector<std::byte> decoded(linear_size, std::byte{0xab});
        CHECK(surface.tile(linear, tiled, pitch));
        CHECK(surface.detile(tiled, decoded, pitch));
        std::vector<std::byte> expected(linear_size, std::byte{0xab});
        for (std::size_t y = 0; y < height; ++y)
            std::copy_n(linear.begin() + y * pitch, row_bytes, expected.begin() + y * pitch);
        CHECK(decoded == expected);
        std::vector<std::byte> reference(linear_size, std::byte{0xab});
        for (std::size_t y = 0; y < height; ++y) {
            for (std::size_t x = 0; x < width; ++x) {
                std::size_t offset;
                CHECK(surface.element_offset(x, y, offset));
                std::copy_n(tiled.begin() + offset, bpe, reference.begin() + y * pitch + x * bpe);
            }
        }
        CHECK(decoded == reference);
        std::vector<std::byte> encoded(tiled.size(), std::byte{0xcc});
        CHECK(surface.tile(decoded, encoded, pitch));
        CHECK(encoded == tiled);
        std::vector<bool> active(tiled.size());
        for (std::size_t y = 0; y < height; ++y) {
            for (std::size_t x = 0; x < width; ++x) {
                std::size_t offset;
                CHECK(surface.element_offset(x, y, offset));
                for (std::size_t byte = 0; byte < bpe; ++byte) {
                    CHECK(tiled[offset + byte] == linear[y * pitch + x * bpe + byte]);
                    active[offset + byte] = true;
                }
            }
        }
        for (std::size_t i = 0; i < tiled.size(); ++i) CHECK(active[i] || tiled[i] == std::byte{0xcc});

        const auto before_tiled = tiled, before_decoded = decoded;
        CHECK(!surface.tile(std::span(linear).first(linear_size - 1), tiled, pitch));
        CHECK(!surface.tile(linear, std::span(tiled).first(tiled.size() - 1), pitch));
        CHECK(!surface.detile(std::span(tiled).first(tiled.size() - 1), decoded, pitch));
        CHECK(!surface.detile(tiled, std::span(decoded).first(linear_size - 1), pitch));
        CHECK(!surface.tile(linear, tiled, row_bytes - 1));
        CHECK(!surface.detile(tiled, decoded, row_bytes - 1));
        CHECK(!surface.tile({}, tiled, pitch));
        CHECK(!surface.detile(tiled, {}, pitch));
        CHECK(tiled == before_tiled && decoded == before_decoded);
    }
    std::size_t offset = 123;
    CHECK(!surface.element_offset(width, 0, offset));
    CHECK(!surface.element_offset(0, height, offset));
    CHECK(offset == 123);
    std::vector<std::byte> shared(std::max(surface.tiled_size(), width * height * bpe) + 1);
    const auto before = shared;
    CHECK(!surface.tile(shared, shared, row_bytes));
    CHECK(!surface.detile(shared, shared, row_bytes));
    CHECK(!surface.tile(std::span(shared).subspan(1), std::span(shared).first(shared.size() - 1), row_bytes));
    CHECK(!surface.detile(std::span(shared).first(shared.size() - 1), std::span(shared).subspan(1), row_bytes));
    CHECK(shared == before);
    return 0;
}

namespace layout = recity::gfx10;

layout::TiledLayoutDesc MakeDesc(std::uint32_t dimension, std::uint64_t width, std::uint32_t height,
                                 std::uint32_t depth_or_array, std::uint32_t mips, std::uint32_t element_bytes,
                                 std::uint32_t block, std::uint32_t swizzle) {
    layout::TiledLayoutDesc d;
    d.dimension = dimension;
    d.width = width;
    d.height = height;
    d.depth_or_array = depth_or_array;
    d.mips = mips;
    d.element_bytes = element_bytes;
    d.block = block;
    d.swizzle = swizzle;
    return d;
}

// The two layouts the Port of the Americas checked against the real TTPF chunks (abi_matrix 8.30), the 4 KiB
// compact profile from docs/textures.md, a 256B_D layout and the thick 3D blocks.
int check_texture_layouts() {
    // 1024x1024 BC5 (16-byte blocks), 9 mips, SW_64KB_D: tail from mip 3, mips 2..0 at tiles 1, 2, 6 (16, 4, 1
    // tiles); 22 tiles, 3 standard / 6 packed mips sharing the tile at offset 0.
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(3, 1024, 1024, 1, 9, 16, 4, 10), l));
        CHECK(l.swizzle == 10 && l.thick == false && l.slices == 1 && l.mips == 9 && l.first_tail_mip == 3);
        CHECK(l.block[0] == 64 && l.block[1] == 64 && l.block[2] == 1);
        CHECK(l.slice_size == 22u * 65536u && l.size == l.slice_size);
        CHECK(l.standard_mips.size() == 3);
        CHECK(l.standard_mips[0].offset == 6u * 65536u && l.standard_mips[0].pitch == 256 &&
              l.standard_mips[0].rows == 256);
        CHECK(l.standard_mips[1].offset == 2u * 65536u && l.standard_mips[1].pitch == 128 &&
              l.standard_mips[1].rows == 128);
        CHECK(l.standard_mips[2].offset == 65536u && l.standard_mips[2].pitch == 64 && l.standard_mips[2].rows == 64);
        layout::TiledResourceTiling t;
        CHECK(layout::tiled_resource_tiling(l, t));
        CHECK(t.total_tiles == 22 && t.packed.standard_mips == 3 && t.packed.packed_mips == 6 &&
              t.packed.packed_tiles == 1 && t.packed.packed_start == 0);
        CHECK(t.shape[0] == 256 && t.shape[1] == 256 && t.shape[2] == 1);
        CHECK(t.subresources.size() == 9);
        CHECK(t.subresources[0].width == 4 && t.subresources[0].height == 4 && t.subresources[0].depth == 1 &&
              t.subresources[0].start == 6);
        CHECK(t.subresources[1].width == 2 && t.subresources[1].height == 2 && t.subresources[1].start == 2);
        CHECK(t.subresources[2].width == 1 && t.subresources[2].height == 1 && t.subresources[2].start == 1);
        for (std::size_t m = 3; m < 9; ++m)
            CHECK(t.subresources[m].width == 0 && t.subresources[m].height == 0 && t.subresources[m].depth == 0 &&
                  t.subresources[m].start == layout::tiled_packed_tile);
    }
    // 512x512x32 BC7 array, 10 mips, SW_64KB_D: slice-major, 6 tiles per slice, tail from mip 2; slice 21 mip 0 at
    // tile 128 (2 + 21 * 6). D3D12 subresource order (mip + slice * mips).
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(3, 512, 512, 32, 10, 16, 4, 10), l));
        CHECK(l.slices == 32 && l.first_tail_mip == 2 && l.slice_size == 6u * 65536u && l.size == 192u * 65536u);
        layout::TiledResourceTiling t;
        CHECK(layout::tiled_resource_tiling(l, t));
        CHECK(t.total_tiles == 192 && t.packed.standard_mips == 2 && t.packed.packed_mips == 8 &&
              t.packed.packed_tiles == 1);
        CHECK(t.subresources.size() == 320);
        CHECK(t.subresources[0].width == 2 && t.subresources[0].height == 2 && t.subresources[0].start == 2);
        CHECK(t.subresources[1].width == 1 && t.subresources[1].height == 1 && t.subresources[1].start == 1);
        CHECK(t.subresources[10].start == 8);
        CHECK(t.subresources[21 * 10].width == 2 && t.subresources[21 * 10].height == 2 &&
              t.subresources[21 * 10].start == 128);
    }
    // 512x256 BC1, 7 mips, SW_4KB_S (docs/textures.md interiors #19): tail from mip 3 at offset 0; mip 2, 1, 0 at
    // offsets 4096, 8192 and 24576 bytes. The 4 KiB block is not a 64 KiB tile, so the shape is zero and slot 10
    // reports whole-resource tile counts in width.
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(3, 512, 256, 1, 7, 8, 4, 5), l));
        CHECK(l.first_tail_mip == 3 && l.slice_size == 90112 && l.size == 90112);
        CHECK(l.standard_mips.size() == 3);
        CHECK(l.standard_mips[2].offset == 4096 && l.standard_mips[1].offset == 8192 &&
              l.standard_mips[0].offset == 24576);
        layout::TiledResourceTiling t;
        CHECK(layout::tiled_resource_tiling(l, t));
        CHECK(t.total_tiles == 2 && t.packed.standard_mips == 3 && t.packed.packed_mips == 4 &&
              t.packed.packed_tiles == 1);
        CHECK(t.shape[0] == 0 && t.shape[1] == 0 && t.shape[2] == 0);
        CHECK(t.subresources.size() == 7);
        CHECK(t.subresources[0].width == 1 && t.subresources[0].height == 1 && t.subresources[0].start == 0);
        CHECK(t.subresources[1].width == 1 && t.subresources[1].height == 1 && t.subresources[1].start == 0);
        CHECK(t.subresources[2].width == 1 && t.subresources[2].height == 1 && t.subresources[2].start == 0);
        CHECK(t.subresources[3].start == layout::tiled_packed_tile);
    }
    // A larger 4 KiB layout: 1024x1024 BC1, 9 mips, tail from mip 4. Mip 0 starts at tile 2 and is 8 tiles wide.
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(3, 1024, 1024, 1, 9, 8, 4, 5), l));
        CHECK(l.first_tail_mip == 4 && l.slice_size == 700416);
        layout::TiledResourceTiling t;
        CHECK(layout::tiled_resource_tiling(l, t));
        CHECK(t.total_tiles == 11 && t.packed.standard_mips == 4 && t.packed.packed_mips == 5);
        CHECK(t.subresources[0].width == 8 && t.subresources[0].height == 1 && t.subresources[0].start == 2);
        CHECK(t.subresources[1].width == 2 && t.subresources[1].height == 1 && t.subresources[1].start == 0);
    }
    // 256B_D (0x102): 4x2 RGBA8, two slices, two mips. No tail (max_in_tail is 0 for 256 B); mips smallest first
    // within each slice: mip 1 at offset 0, mip 0 at 256 bytes, 512 bytes per slice.
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(3, 4, 2, 2, 2, 4, 1, 2), l));
        CHECK(l.block[0] == 8 && l.block[1] == 8 && l.block[2] == 1 && l.first_tail_mip == 2);
        CHECK(l.slice_size == 512 && l.size == 1024 && l.standard_mips.size() == 2);
        CHECK(l.standard_mips[0].offset == 256 && l.standard_mips[1].offset == 0);
        layout::TiledResourceTiling t;
        CHECK(layout::tiled_resource_tiling(l, t));
        CHECK(t.total_tiles == 1 && t.packed.standard_mips == 2 && t.packed.packed_mips == 0 &&
              t.packed.packed_tiles == 0);
        CHECK(t.shape[0] == 0 && t.shape[1] == 0 && t.shape[2] == 0);
        CHECK(t.subresources.size() == 4);
        for (const auto& s : t.subresources)
            CHECK(s.width == 1 && s.height == 1 && s.depth == 1 && s.start == 0);
    }
    // Thick 3D: 128x128x16 RGBA8, 1 mip, SW_64KB_D: a 32x32x16 block is 64 KiB, 16 tiles, 4x4x1 tile shape.
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(4, 128, 128, 16, 1, 4, 1, 10), l));
        CHECK(l.thick && l.slices == 1 && l.slice_size == 1048576 && l.size == 1048576);
        CHECK(l.block[0] == 32 && l.block[1] == 32 && l.block[2] == 16);
        layout::TiledResourceTiling t;
        CHECK(layout::tiled_resource_tiling(l, t));
        CHECK(t.total_tiles == 16 && t.packed.standard_mips == 1 && t.packed.packed_mips == 0);
        CHECK(t.shape[0] == 32 && t.shape[1] == 32 && t.shape[2] == 16);
        CHECK(t.subresources.size() == 1);
        CHECK(t.subresources[0].width == 4 && t.subresources[0].height == 4 && t.subresources[0].depth == 1 &&
              t.subresources[0].start == 0);
    }
    // Thick 3D SW_4KB_S: 64x64x8 RGBA16F (8-byte elements), 1 mip: an 8x8x8 block is 4 KiB, 4 tiles wide.
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(4, 64, 64, 8, 1, 8, 1, 5), l));
        CHECK(l.thick && l.slices == 1 && l.slice_size == 262144 && l.block[0] == 8 && l.block[1] == 8 &&
              l.block[2] == 8);
        layout::TiledResourceTiling t;
        CHECK(layout::tiled_resource_tiling(l, t));
        CHECK(t.total_tiles == 4 && t.shape[0] == 0 && t.shape[1] == 0 && t.shape[2] == 0);
        CHECK(t.subresources.size() == 1 && t.subresources[0].width == 4 && t.subresources[0].height == 1 &&
              t.subresources[0].start == 0);
    }
    // Thick 3D with more than one depth slab (corpus #575 of docs/textures_arrays.md): 32x32x32 RGBA16F (8-byte
    // elements), 1 mip, SW_4KB_S. The 8x8x8 blocks cover four slabs; the single subresource reports all 4 tiles of
    // the 262144-byte volume, not one slab.
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(4, 32, 32, 32, 1, 8, 1, 5), l));
        CHECK(l.slices == 4 && l.slice_size == 65536 && l.size == 262144);
        layout::TiledResourceTiling t;
        CHECK(layout::tiled_resource_tiling(l, t));
        CHECK(t.total_tiles == 4 && t.shape[0] == 0 && t.shape[1] == 0 && t.shape[2] == 0);
        CHECK(t.subresources.size() == 1 && t.subresources[0].width == 4 && t.subresources[0].height == 1 &&
              t.subresources[0].depth == 1 && t.subresources[0].start == 0);
    }
    // Thick 3D 64 KiB blocks across two slabs: 128x128x32 RGBA8, 1 mip, SW_64KB_D: 32 tiles in a 4x4x2 shape (the
    // 32x32x16 block is one 64 KiB tile).
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(4, 128, 128, 32, 1, 4, 1, 10), l));
        CHECK(l.slices == 2 && l.slice_size == 1048576 && l.size == 2097152);
        layout::TiledResourceTiling t;
        CHECK(layout::tiled_resource_tiling(l, t));
        CHECK(t.total_tiles == 32 && t.shape[0] == 32 && t.shape[1] == 32 && t.shape[2] == 16);
        CHECK(t.subresources.size() == 1 && t.subresources[0].width == 4 && t.subresources[0].height == 4 &&
              t.subresources[0].depth == 2 && t.subresources[0].start == 0);
    }
    // A multi-mip thick layout spanning several slabs is refused by the tiling report until the slab mapping is
    // modelled; the layout itself still resolves.
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(4, 32, 32, 32, 2, 8, 1, 5), l));
        layout::TiledResourceTiling t;
        CHECK(!layout::tiled_resource_tiling(l, t));
    }
    // A deep 3D volume: depth counts toward the mip chain length, so 16x16x128 accepts 8 mips (the width/height
    // chain alone would stop at 5).
    {
        layout::TiledTextureLayout l;
        CHECK(layout::tiled_texture_layout(MakeDesc(4, 16, 16, 128, 8, 4, 1, 10), l));
        CHECK(l.mips == 8 && l.slices == 8);
    }
    // Refusals: unmodelled swizzle, 12-byte format, dimension, 1D height, 3D 256B, mip count, block size, and an
    // empty layout for the tiling report.
    {
        layout::TiledTextureLayout l;
        CHECK(!layout::tiled_texture_layout(MakeDesc(3, 16, 16, 1, 1, 4, 1, 1), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(3, 16, 16, 1, 1, 4, 1, 0), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(3, 16, 16, 1, 1, 12, 1, 10), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(3, 16, 16, 1, 1, 3, 1, 10), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(3, 16, 16, 1, 1, 4, 2, 10), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(1, 16, 16, 1, 1, 4, 1, 10), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(2, 16, 2, 1, 1, 4, 1, 10), l));
        CHECK(layout::tiled_texture_layout(MakeDesc(2, 16, 1, 1, 1, 4, 1, 10), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(4, 16, 16, 4, 1, 4, 1, 2), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(3, 4, 2, 1, 0, 4, 1, 10), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(3, 4, 2, 1, 4, 4, 1, 10), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(3, 0, 2, 1, 1, 4, 1, 10), l));
        CHECK(!layout::tiled_texture_layout(MakeDesc(3, 4, 2, 0, 1, 4, 1, 10), l));
        layout::TiledResourceTiling t;
        CHECK(!layout::tiled_resource_tiling(layout::TiledTextureLayout{}, t));
    }
    return 0;
}

int main() {
    CHECK(check_texture_layouts() == 0);
    // Source byte offsets reconstructed by calling ttpf_mips.detile on synthetic address-labelled bytes,
    // three passes (address >> 0/8/16). Extent 300x130; points (4,4), (32,16), (299,129).
    constexpr std::size_t answers[2][5][3] = {
        {{68, 2304, 59419}, {72, 3072, 100502}, {192, 5120, 201244},
         {384, 45056, 365144}, {768, 86016, 698576}},
        {{36, 2304, 84051}, {72, 3072, 198806}, {192, 9216, 336412},
         {320, 12288, 533048}, {768, 36864, 952432}}};
    constexpr std::array<std::array<std::size_t, 2>, 3> points{{{4, 4}, {32, 16}, {299, 129}}};
    unsigned mode_index = 0;
    for (const auto mode : {TileMode::sw_4kb_s, TileMode::sw_64kb_d}) {
        unsigned bpe_index = 0;
        for (const std::size_t bpe : {1, 2, 4, 8, 16}) {
            TiledSurface2D surface;
            CHECK(TiledSurface2D::make(mode, bpe, 300, 130, surface));
            for (unsigned i = 0; i < points.size(); ++i) {
                std::size_t offset;
                CHECK(surface.element_offset(points[i][0], points[i][1], offset));
                CHECK(offset == answers[mode_index][bpe_index][i]);
            }
            CHECK(check_surface(mode, bpe, 1, 1) == 0);
            CHECK(check_surface(mode, bpe, 33, 17) == 0);
            CHECK(check_surface(mode, bpe, 300, 130) == 0);
            CHECK(check_surface(mode, bpe, surface.tile_width() * 2, surface.tile_height() * 2) == 0);
            ++bpe_index;
        }
        ++mode_index;
    }
    TiledSurface2D invalid;
    for (const std::size_t bpe : {0, 3, 12, 32})
        CHECK(!TiledSurface2D::make(TileMode::sw_4kb_s, bpe, 1, 1, invalid));
    CHECK(!TiledSurface2D::make(TileMode(99), 4, 1, 1, invalid));
    CHECK(!TiledSurface2D::make(TileMode::sw_4kb_s, 4, 0, 1, invalid));
    CHECK(!TiledSurface2D::make(TileMode::sw_4kb_s, 4, 1, 0, invalid));
    constexpr auto max = std::numeric_limits<std::size_t>::max();
    for (const auto mode : {TileMode::sw_4kb_s, TileMode::sw_64kb_d}) {
        CHECK(!TiledSurface2D::make(mode, 16, max, 1, invalid));
        CHECK(!TiledSurface2D::make(mode, 1, max, max, invalid));
        CHECK(!TiledSurface2D::make(mode, 1, 1, max, invalid));
    }
    CHECK(invalid.tiled_size() == 0);
    std::size_t offset;
    CHECK(!invalid.element_offset(0, 0, offset));
    CHECK(!invalid.tile({}, {}, 0));
    CHECK(!invalid.detile({}, {}, 0));
    TiledSurface2D surface;
    CHECK(TiledSurface2D::make(TileMode::sw_4kb_s, 4, 1, 3, surface));
    std::vector<std::byte> tiled(surface.tiled_size()), linear(12);
    CHECK(!surface.tile(linear, tiled, max));
    CHECK(!surface.detile(tiled, linear, max));
    std::puts("gfx10_tiling: 40 surface round trips, padded bijections, 30 Python offsets and console tiled texture "
              "layouts passed");
    return 0;
}
