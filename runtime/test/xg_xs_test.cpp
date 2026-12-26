// Checks the registered xg_xs.dll shim against the call shapes measured in the game executable (runtime/shims/xg_xs.cpp).
//
// Both exports are resolved through rt::shims::find, so this is the table the runtime installs. The checks:
// XGSuggestSwizzleMode recommends the linear mode (0x100) and refuses a null out pointer; XGCreateTextureComputer
// answers S_OK and hands out a computer that keeps the 56-byte description; slots 2-6 and 8-10 model the linear
// layout, the host write hook and slot 10's D3D12/console tiling answers, and unmodelled descriptions are refused
// without writing.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "shims.h"
#include "xg_xs.h"

namespace {

using CreateFn = HRESULT(__stdcall*)(const void*, void**);
using SuggestFn = HRESULT(__stdcall*)(const void*, uint32_t, uint32_t*);
using ReleaseFn = ULONG(__stdcall*)(void*);
using Slot2Fn = HRESULT(__stdcall*)(void*, void*);
using Slot3Fn = uint64_t(__stdcall*)(void*);
using Slot5Fn = uint64_t(__stdcall*)(void*, uint32_t, uint32_t);
using Slot6Fn = uint64_t(__stdcall*)(void*, uint32_t, uint32_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t*);
using Slot9Fn = HRESULT(__stdcall*)(void*, void*, uint32_t, uint32_t, uint32_t, const void*, uint32_t, uint32_t);
using Slot8Fn = HRESULT(__stdcall*)(void*, void*, uint32_t, uint32_t, const void*, uint32_t, uint32_t);
using Slot10Fn = HRESULT(__stdcall*)(void*, uint32_t*, void*, void*, uint32_t*, uint32_t, void*);
constexpr HRESULT kNotImpl = static_cast<HRESULT>(rt::shims::kENotImpl);

int g_checks = 0;
int g_failures = 0;

void check(bool condition, const char* what) {
    ++g_checks;
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) ++g_failures;
}

bool all_bytes(const uint8_t* p, size_t n, uint8_t value) {
    for (size_t i = 0; i < n; ++i)
        if (p[i] != value) return false;
    return true;
}

// The Vulkan device's hook: slot 8 tells it which subresource range it just wrote (destination + linear offset).
void* g_hook_dst = nullptr;
std::uint64_t g_hook_offset = 0;
std::uint32_t g_hook_size = 0;
int g_hook_calls = 0;
void record_host_write(const void* destination, std::uint64_t offset, std::uint32_t size) {
    g_hook_dst = const_cast<void*>(destination);
    g_hook_offset = offset;
    g_hook_size = size;
    ++g_hook_calls;
}

}  // namespace

int main() {
    auto create = reinterpret_cast<CreateFn>(rt::shims::find("xg_xs.dll", "XGCreateTextureComputer"));
    auto suggest = reinterpret_cast<SuggestFn>(rt::shims::find("xg_xs.dll", "XGSuggestSwizzleMode"));
    check(create != nullptr, "XGCreateTextureComputer is registered");
    check(suggest != nullptr, "XGSuggestSwizzleMode is registered");
    check(rt::shims::owns_dll("xg_xs.dll"), "the registry owns xg_xs.dll");
    if (!create || !suggest) return 1;

    uint8_t desc[0x38] = {};
    uint32_t mode = 0x1234;
    check(suggest(desc, 0, &mode) == S_OK, "XGSuggestSwizzleMode returns S_OK");
    check(mode == 0x100, "XGSuggestSwizzleMode writes the linear mode encoding 0x100");
    mode = 0x1234;
    check(suggest(desc, 0, nullptr) == E_POINTER, "XGSuggestSwizzleMode(null mode) is E_POINTER");
    check(mode == 0x1234, "XGSuggestSwizzleMode with a null out pointer writes nothing");

    check(create(desc, nullptr) == E_POINTER, "XGCreateTextureComputer(desc, nullptr) is E_POINTER");
    void* computer = nullptr;
    check(create(desc, &computer) == S_OK, "XGCreateTextureComputer returns S_OK");
    check(computer != nullptr, "XGCreateTextureComputer stores a computer");
    if (!computer) return 1;

    void* const* vtable = *static_cast<void* const* const*>(computer);
    uint8_t layout[0x1b38];
    std::memset(layout, 0xcd, sizeof(layout));
    // A zero description has no format: slot 2 zeroes the structure (the title's callers read it without checking
    // the HRESULT) and answers E_NOTIMPL.
    check(reinterpret_cast<Slot2Fn>(vtable[2])(computer, layout) == kNotImpl,
          "slot 2 refuses an unknown format with E_NOTIMPL");
    check(all_bytes(layout, sizeof(layout), 0), "slot 2 zeroes the layout structure when it refuses");

    uint8_t dst[64];
    std::memset(dst, 0xcd, sizeof(dst));
    const uint8_t src[64] = {};
    check(reinterpret_cast<Slot8Fn>(vtable[8])(computer, dst, 0, 0, src, 16, 64) == kNotImpl,
          "slot 8 refuses an unknown format with E_NOTIMPL");
    check(all_bytes(dst, sizeof(dst), 0xcd), "slot 8 writes nothing when it refuses");

    // Linear layout (0x100): 4x2 RGBA8, two array slices, two mips. Rows are padded to 256 bytes, subresources are
    // 512-aligned, layers are `array_slice_stride` apart, total 64 KiB:
    //   0 = (slice0,mip0) 512 bytes at 0; 1 = (slice0,mip1) 256 bytes at 512;
    //   2 = (slice1,mip0) 512 bytes at 1024; 3 = (slice1,mip1) 256 bytes at 1536; array_slice_stride 1024.
    uint8_t linear_desc[0x38] = {};
    const uint32_t dim = 3, height = 2, depth = 2, mips = 2, format = 28, tex_layout = 0x100;
    const uint64_t width = 4;
    std::memcpy(linear_desc + 0, &dim, 4);
    std::memcpy(linear_desc + 16, &width, 8);
    std::memcpy(linear_desc + 24, &height, 4);
    const uint16_t depth16 = static_cast<uint16_t>(depth), mips16 = static_cast<uint16_t>(mips);
    std::memcpy(linear_desc + 28, &depth16, 2);
    std::memcpy(linear_desc + 30, &mips16, 2);
    std::memcpy(linear_desc + 32, &format, 4);
    std::memcpy(linear_desc + 44, &tex_layout, 4);
    void* linear_computer = nullptr;
    check(create(linear_desc, &linear_computer) == S_OK && linear_computer != nullptr,
          "a linear description gets a computer with S_OK");
    if (!linear_computer) return 1;
    const auto* linear_vtable = *static_cast<void* const* const*>(linear_computer);

    // Slot 2: GetResourceLayout (0x1b38 bytes: header 0x18, one plane layout 0x6c8 at 0x18, mips from 0x50).
    std::memset(layout, 0xcd, sizeof(layout));
    const auto rd32 = [&](std::size_t at) {
        uint32_t v = 0;
        std::memcpy(&v, layout + at, sizeof(v));
        return v;
    };
    const auto rd64 = [&](std::size_t at) {
        uint64_t v = 0;
        std::memcpy(&v, layout + at, sizeof(v));
        return v;
    };
    check(reinterpret_cast<Slot2Fn>(linear_vtable[2])(linear_computer, layout) == S_OK,
          "slot 2 fills the layout with S_OK");
    check(rd64(0x00) == 65536 && rd64(0x08) == 65536 && rd32(0x10) == 2 && rd32(0x14) == 1,
          "slot 2 header: 64 KiB total and base alignment, 2 mips, 1 plane");
    check(rd32(0x18 + 0x00) == 1 && rd64(0x18 + 0x08) == 65536 && rd64(0x18 + 0x10) == 1024 &&
              rd64(0x18 + 0x18) == 65536 && rd32(0x18 + 0x20) == 4,
          "slot 2 plane 0 header: default usage, size, array slice stride 1024, alignment, 4 bytes per texel");
    const std::size_t m0 = 0x50, m1 = 0x50 + 0x70;
    check(rd64(m0 + 0x00) == 512 && rd64(m0 + 0x08) == 0 && rd64(m0 + 0x10) == 512 &&
              rd32(m0 + 0x18) == 64 && rd32(m0 + 0x1c) == 256 && rd32(m0 + 0x20) == 256 &&
              rd32(m0 + 0x24) == 64 && rd32(m0 + 0x28) == 2 && rd32(m0 + 0x2c) == 1 && rd32(m0 + 0x30) == 4,
          "slot 2 mip 0 entry: 512 bytes, offset 0, slice 512, pitch 64 pixels / 256 bytes, rows 2, width 4");
    check(rd64(m1 + 0x00) == 256 && rd64(m1 + 0x08) == 512 && rd64(m1 + 0x10) == 256 &&
              rd32(m1 + 0x18) == 64 && rd32(m1 + 0x1c) == 256 && rd32(m1 + 0x28) == 1 &&
              rd32(m1 + 0x30) == 2,
          "slot 2 mip 1 entry: 256 bytes, offset 512, slice 256, pitch 64 pixels / 256 bytes, rows 1, width 2");

    // Slots 3-5: resource size, base alignment and mip offset.
    check(reinterpret_cast<Slot3Fn>(linear_vtable[3])(linear_computer) == 65536,
          "slot 3: the resource size is the 64 KiB-rounded total");
    check(reinterpret_cast<Slot3Fn>(linear_vtable[4])(linear_computer) == 65536,
          "slot 4: the base alignment is 64 KiB");
    check(reinterpret_cast<Slot5Fn>(linear_vtable[5])(linear_computer, 0, 0) == 0 &&
              reinterpret_cast<Slot5Fn>(linear_vtable[5])(linear_computer, 0, 1) == 512 &&
              reinterpret_cast<Slot5Fn>(linear_vtable[5])(linear_computer, 0, 2) == 0 &&
              reinterpret_cast<Slot5Fn>(linear_vtable[5])(linear_computer, 1, 0) == 0,
          "slot 5: mip offsets 0 and 512 for plane 0; out-of-range mip or plane is 0");

    // Slot 6: GetTexelElementOffsetBytes.
    uint32_t bit_offset = 0x1234;
    const auto slot6 = reinterpret_cast<Slot6Fn>(linear_vtable[6]);
    check(slot6(linear_computer, 0, 0, 0, 0, 0, 0, &bit_offset) == 0 && bit_offset == 0,
          "slot 6: mip 0 (0,0) is offset 0 and clears bit offset");
    check(slot6(linear_computer, 0, 0, 1, 1, 0, 0, nullptr) == 1 * 4 + 1 * 256,
          "slot 6: mip 0 (1,1) is x * 4 + y * 256 into the padded row");
    check(slot6(linear_computer, 0, 1, 0, 0, 0, 0, nullptr) == 512,
          "slot 6: mip 1 of slice 0 is offset 512");
    check(slot6(linear_computer, 0, 0, 1, 0, 1, 0, nullptr) == 1024 + 4,
          "slot 6: slice 1 mip 0 is offset 1024 + x * 4");
    check(slot6(linear_computer, 0, 0, 0, 0, 2, 0, nullptr) == 0 && slot6(linear_computer, 1, 0, 0, 0, 0, 0, nullptr) == 0,
          "slot 6: an out-of-range slice or plane is 0");

    rt::xg_xs::set_host_write_hook(&record_host_write);
    uint8_t linear_dst[0x900];
    std::memset(linear_dst, 0xcd, sizeof(linear_dst));
    uint8_t s0[32], s1[8], s2[32], s3[8];
    for (int i = 0; i < 32; ++i) { s0[i] = uint8_t(0x10 + i); s2[i] = uint8_t(0x60 + i); }
    for (int i = 0; i < 8; ++i) { s1[i] = uint8_t(0x40 + i); s3[i] = uint8_t(0x80 + i); }
    check(reinterpret_cast<Slot8Fn>(linear_vtable[8])(linear_computer, linear_dst, 0, 0, s0, 16, 32) == S_OK &&
              std::memcmp(linear_dst + 0, s0, 16) == 0 && std::memcmp(linear_dst + 256, s0 + 16, 16) == 0 &&
              all_bytes(linear_dst + 16, 240, 0xcd),
          "slot 8 copies rows 0 and 1 of subresource 0 into 256-byte padded rows at offset 0");
    check(g_hook_calls == 1 && g_hook_dst == linear_dst && g_hook_offset == 0 && g_hook_size == 512,
          "slot 8 tells the host write hook about subresource 0 (offset 0, 512 bytes)");
    check(reinterpret_cast<Slot8Fn>(linear_vtable[8])(linear_computer, linear_dst, 0, 1, s1, 8, 8) == S_OK &&
              std::memcmp(linear_dst + 512, s1, 8) == 0,
          "slot 8 copies mip 1 of slice 0 at offset 512");
    check(g_hook_calls == 2 && g_hook_offset == 512 && g_hook_size == 256,
          "slot 8 tells the host write hook about mip 1 of slice 0 (offset 512, 256 bytes)");
    check(reinterpret_cast<Slot8Fn>(linear_vtable[8])(linear_computer, linear_dst, 0, 2, s2, 16, 32) == S_OK &&
              std::memcmp(linear_dst + 1024, s2, 16) == 0 && std::memcmp(linear_dst + 1280, s2 + 16, 16) == 0,
          "slot 8 copies slice 1 mip 0 at offset 1024");
    check(g_hook_calls == 3 && g_hook_offset == 1024 && g_hook_size == 512,
          "slot 8 tells the host write hook about slice 1 mip 0 (offset 1024, 512 bytes)");
    check(reinterpret_cast<Slot8Fn>(linear_vtable[8])(linear_computer, linear_dst, 0, 3, s3, 8, 8) == S_OK &&
              std::memcmp(linear_dst + 1536, s3, 8) == 0 && linear_dst[1544] == 0xcd,
          "slot 8 copies slice 1 mip 1 at offset 1536 and leaves the bytes after it");
    check(g_hook_calls == 4 && g_hook_offset == 1536 && g_hook_size == 256,
          "slot 8 tells the host write hook about slice 1 mip 1 (offset 1536, 256 bytes)");
    std::memset(linear_dst, 0xcd, sizeof(linear_dst));
    check(reinterpret_cast<Slot8Fn>(linear_vtable[8])(linear_computer, linear_dst, 0, 4, s0, 16, 32) ==
                  E_INVALIDARG && all_bytes(linear_dst, sizeof(linear_dst), 0xcd),
          "slot 8 refuses a subresource past the texture without writing");
    check(g_hook_calls == 4, "a refused slot 8 copy does not call the host write hook");
    // A narrower source row pitch copies only that many bytes per row (min of source and layout pitch).
    std::memset(linear_dst, 0xcd, sizeof(linear_dst));
    check(reinterpret_cast<Slot8Fn>(linear_vtable[8])(linear_computer, linear_dst, 0, 0, s0, 8, 16) == S_OK &&
              std::memcmp(linear_dst + 0, s0, 8) == 0 && std::memcmp(linear_dst + 256, s0 + 8, 8) == 0 &&
              linear_dst[8] == 0xcd,
          "slot 8 copies the narrower source row pitch into the padded rows");
    // With no hook the copy still lands in the pages and nothing else happens.
    rt::xg_xs::set_host_write_hook(nullptr);
    std::memset(linear_dst, 0xcd, sizeof(linear_dst));
    const unsigned hooks_before = g_hook_calls;
    check(reinterpret_cast<Slot8Fn>(linear_vtable[8])(linear_computer, linear_dst, 0, 0, s0, 16, 32) == S_OK &&
              std::memcmp(linear_dst, s0, 16) == 0 && g_hook_calls == hooks_before,
          "without a hook slot 8 still copies and calls nothing");
    rt::xg_xs::set_host_write_hook(&record_host_write);
    std::memset(linear_dst, 0xcd, sizeof(linear_dst));
    // Slot 9: CopyFromSubresource reads a layout subresource from the title's pages into tight rows.
    {
        std::vector<uint8_t> pages(0x10000, 0);
        std::memset(linear_dst, 0, sizeof(linear_dst));
        const auto slot8 = reinterpret_cast<Slot8Fn>(linear_vtable[8]);
        const auto slot9 = reinterpret_cast<Slot9Fn>(linear_vtable[9]);
        rt::xg_xs::set_host_write_hook(nullptr);
        check(slot8(linear_computer, pages.data(), 0, 0, s0, 16, 32) == S_OK, "slot 9 setup: slot 8 fills subresource 0");
        rt::xg_xs::set_host_write_hook(&record_host_write);
        uint8_t tight[64];
        std::memset(tight, 0xee, sizeof(tight));
        check(slot9(linear_computer, tight, 0, 0, 0, pages.data(), 16, 32) == S_OK &&
                  std::memcmp(tight, s0, 16) == 0 && std::memcmp(tight + 16, s0 + 16, 16) == 0,
              "slot 9 copies subresource 0's padded rows into tight rows from the pages");
        check(slot9(linear_computer, tight, 0, 4, 0, pages.data(), 16, 32) != S_OK,
              "slot 9 refuses a subresource past the texture");
        // A null destination or source is refused.
        check(slot9(linear_computer, nullptr, 0, 0, 0, pages.data(), 16, 32) != S_OK &&
                  slot9(linear_computer, tight, 0, 0, 0, nullptr, 16, 32) != S_OK,
              "slot 9 refuses a null source or destination");
    }
    // A 3D texture: 4x4x2 RGBA8, 1 mip; depth slices are inside the single subresource (slice pitch = 256 * 4).
    uint8_t volume_desc[0x38] = {};
    const uint32_t dim3d = 4, height4 = 4, depth2 = 2, mips1 = 1;
    const uint16_t depth2_16 = static_cast<uint16_t>(depth2), mips1_16 = static_cast<uint16_t>(mips1);
    std::memcpy(volume_desc + 0, &dim3d, 4);
    std::memcpy(volume_desc + 16, &width, 8);
    std::memcpy(volume_desc + 24, &height4, 4);
    std::memcpy(volume_desc + 28, &depth2_16, 2);
    std::memcpy(volume_desc + 30, &mips1_16, 2);
    std::memcpy(volume_desc + 32, &format, 4);
    std::memcpy(volume_desc + 44, &tex_layout, 4);
    void* volume_computer = nullptr;
    check(create(volume_desc, &volume_computer) == S_OK && volume_computer != nullptr, "a 3D description gets a computer");
    if (volume_computer) {
        const auto* volume_vtable = *static_cast<void* const* const*>(volume_computer);
        check(reinterpret_cast<Slot6Fn>(volume_vtable[6])(volume_computer, 0, 0, 1, 2, 1, 0, nullptr) ==
                  1 * 4 + 2 * 256 + 1 * 1024,
              "slot 6: a volume's z slice adds z * slice pitch");
    }
    // A 3D texture with MipLevels 0 resolves to the full chain, depth included: 4x4x8 RGBA8 -> 4 mips; mip 3 is
    // 256 bytes at offset 10752 (mips 0..2 occupy 8192 + 2048 + 512 at 512-aligned offsets).
    uint8_t volume_zero_mips[0x38] = {};
    const uint16_t depth8_16 = 8, mips0_16 = 0;
    std::memcpy(volume_zero_mips + 0, &dim3d, 4);
    std::memcpy(volume_zero_mips + 16, &width, 8);
    std::memcpy(volume_zero_mips + 24, &height4, 4);
    std::memcpy(volume_zero_mips + 28, &depth8_16, 2);
    std::memcpy(volume_zero_mips + 30, &mips0_16, 2);
    std::memcpy(volume_zero_mips + 32, &format, 4);
    std::memcpy(volume_zero_mips + 44, &tex_layout, 4);
    void* zero_mips_computer = nullptr;
    check(create(volume_zero_mips, &zero_mips_computer) == S_OK && zero_mips_computer != nullptr,
          "a zero-mip 3D description gets a computer");
    if (zero_mips_computer) {
        const auto* zero_mips_vtable = *static_cast<void* const* const*>(zero_mips_computer);
        std::memset(layout, 0xcd, sizeof(layout));
        const std::size_t m3 = 0x50 + 3 * 0x70;
        check(reinterpret_cast<Slot2Fn>(zero_mips_vtable[2])(zero_mips_computer, layout) == S_OK &&
                  rd64(0x00) == 65536 && rd32(0x10) == 4 && rd32(0x14) == 1 && rd64(m3 + 0x00) == 256 &&
                  rd64(m3 + 0x08) == 10752 && rd32(m3 + 0x2c) == 1,
              "slot 2: a volume's zero MipLevels resolves to the full chain including depth (4 mips, mip 3 at 10752)");
    }
    rt::xg_xs::set_host_write_hook(nullptr);
    std::memset(linear_dst, 0xcd, sizeof(linear_dst));
    // A non-linear layout (0x102, the helper's tiled case): slot 8 still models only the linear layout.
    uint8_t tiled_desc[0x38];
    std::memcpy(tiled_desc, linear_desc, sizeof(tiled_desc));
    const uint32_t tiled_layout = 0x102;
    std::memcpy(tiled_desc + 44, &tiled_layout, 4);
    void* tiled_computer = nullptr;
    check(create(tiled_desc, &tiled_computer) == S_OK && tiled_computer != nullptr,
          "a tiled description gets a computer");
    if (tiled_computer) {
        const auto* tiled_vtable = *static_cast<void* const* const*>(tiled_computer);
        check(reinterpret_cast<Slot8Fn>(tiled_vtable[8])(tiled_computer, linear_dst, 0, 0, s0, 16, 32) == kNotImpl &&
                  all_bytes(linear_dst, sizeof(linear_dst), 0xcd),
              "slot 8 refuses a tiled layout with E_NOTIMPL and writes nothing");
        check(g_hook_calls == hooks_before, "a tiled layout does not call the host write hook");
        rt::xg_xs::set_host_write_hook(nullptr);
    }

    // Slot 10: GetResourceTiling (D3D12 shapes: 12-byte packed desc, 12-byte tile shape, 12-byte subresource tilings).
    // The packed desc sits in a 16-byte buffer whose last 4 bytes are a canary: the call must write only the 12-byte
    // D3D12_PACKED_MIP_INFO (UINT8 standard, UINT8 packed, then UINT32 packed tiles and start).
    {
        // Recreate the linear description in the shared computer before asking for its tiling.
        void* tiling_computer = nullptr;
        check(create(linear_desc, &tiling_computer) == S_OK && tiling_computer != nullptr, "slot 10 setup computer");
        if (tiling_computer) {
            const auto* tv = *static_cast<void* const* const*>(tiling_computer);
            std::uint32_t num_tiles = 999, tilings_count = 16;
            std::uint8_t packed_desc[16], tile_shape[12], tilings[16 * 12];
            std::memset(packed_desc, 0xcd, sizeof(packed_desc));
            std::memset(tile_shape, 0xcd, sizeof(tile_shape));
            std::memset(tilings, 0xcd, sizeof(tilings));
            const auto rd = [](const void* p, std::size_t at, int n) {
                std::uint64_t v = 0;
                std::memcpy(&v, static_cast<const std::uint8_t*>(p) + at, n);
                return v;
            };
            check(reinterpret_cast<Slot10Fn>(tv[10])(tiling_computer, &num_tiles, packed_desc, tile_shape,
                                                      &tilings_count, 0, tilings) == S_OK,
                  "slot 10 returns S_OK for the linear description");
            // 4x2 RGBA8, two slices, two mips: both mips are packed (one tile per slice), total 2 tiles, tile shape
            // 128x128x1 texels, two subresource tilings per slice with D3D12_PACKED_TILE.
            check(num_tiles == 2 && rd(packed_desc, 0, 1) == 0 && rd(packed_desc, 1, 1) == 2 &&
                      rd(packed_desc, 4, 4) == 1 && rd(packed_desc, 8, 4) == 0 &&
                      all_bytes(packed_desc + 12, 4, 0xcd),
                  "slot 10 packed mip info: 0 standard, 2 packed, 1 packed tile, start 0, 4-byte canary untouched");
            check(rd(tile_shape, 0, 4) == 128 && rd(tile_shape, 4, 4) == 128 && rd(tile_shape, 8, 4) == 1,
                  "slot 10 standard tile shape is 128x128x1 for 32-bit texels");
            check(tilings_count == 4 && rd(tilings, 0, 4) == 0 && rd(tilings, 4, 2) == 0 && rd(tilings, 6, 2) == 0 &&
                      rd(tilings, 8, 4) == 0xffffffffu,
                  "slot 10 reports four packed subresource tilings with D3D12_PACKED_TILE");
            // Starting at subresource 2 returns the two slice-1 entries; starting past the end returns zero.
            std::uint32_t from = 2;
            check(reinterpret_cast<Slot10Fn>(tv[10])(tiling_computer, nullptr, nullptr, nullptr, &from, 2, tilings) ==
                      S_OK && from == 2,
                  "slot 10 with FirstSubresource 2 returns the two remaining entries");
            std::uint32_t past = 4;
            check(reinterpret_cast<Slot10Fn>(tv[10])(tiling_computer, nullptr, nullptr, nullptr, &past, 4, tilings) ==
                      S_OK && past == 0,
                  "slot 10 with FirstSubresource 4 past the four entries reports zero");
            std::uint32_t from1 = 10;
            check(reinterpret_cast<Slot10Fn>(tv[10])(tiling_computer, nullptr, nullptr, nullptr, &from1, 3, tilings) ==
                      S_OK && from1 == 1,
                  "slot 10 with FirstSubresource 3 returns the last entry");
        }
    }

    // Tiled layouts (0x102 SW_256B_D, 0x105 SW_4KB_S, 0x10a SW_64KB_D): slot 10 reports the console GFX10 order
    // (mip tail at offset 0, mips smallest first, slice-major arrays, thick 3D blocks).
    {
        const auto make_desc = [](std::uint8_t* out, std::uint32_t dimension, std::uint64_t w, std::uint32_t h,
                                  std::uint32_t depth_or_array, std::uint32_t mip_levels, std::uint32_t format_id,
                                  std::uint32_t layout_word) {
            std::memset(out, 0, 0x38);
            const std::uint16_t depth16 = static_cast<std::uint16_t>(depth_or_array);
            const std::uint16_t mips16 = static_cast<std::uint16_t>(mip_levels);
            std::memcpy(out + 0, &dimension, 4);
            std::memcpy(out + 16, &w, 8);
            std::memcpy(out + 24, &h, 4);
            std::memcpy(out + 28, &depth16, 2);
            std::memcpy(out + 30, &mips16, 2);
            std::memcpy(out + 32, &format_id, 4);
            std::memcpy(out + 44, &layout_word, 4);
        };
        const auto rd = [](const void* p, std::size_t at, int n) {
            std::uint64_t v = 0;
            std::memcpy(&v, static_cast<const std::uint8_t*>(p) + at, n);
            return v;
        };
        // 1024x1024 BC5, 9 mips, SW_64KB_D: tail from mip 3; mips 2, 1, 0 at tiles 1, 2, 6 (1, 4, 16 tiles).
        std::uint8_t tiled64[0x38];
        make_desc(tiled64, 3, 1024, 1024, 1, 9, 83, 0x10a);
        void* c64 = nullptr;
        check(create(tiled64, &c64) == S_OK && c64 != nullptr, "a 64KB_D description gets a computer");
        if (c64) {
            const auto* v = *static_cast<void* const* const*>(c64);
            std::uint32_t num_tiles = 999, count = 16;
            std::uint8_t packed_desc[16], tile_shape[12], entries[16 * 12];
            std::memset(packed_desc, 0xcd, sizeof(packed_desc));
            std::memset(tile_shape, 0xcd, sizeof(tile_shape));
            std::memset(entries, 0xcd, sizeof(entries));
            check(reinterpret_cast<Slot10Fn>(v[10])(c64, &num_tiles, packed_desc, tile_shape, &count, 0, entries) ==
                      S_OK,
                  "slot 10 returns S_OK for a 64KB_D description");
            check(num_tiles == 22 && rd(packed_desc, 0, 1) == 3 && rd(packed_desc, 1, 1) == 6 &&
                      rd(packed_desc, 4, 4) == 1 && rd(packed_desc, 8, 4) == 0 &&
                      all_bytes(packed_desc + 12, 4, 0xcd),
                  "slot 10 64KB_D: 22 tiles, 3 standard / 6 packed mips, 1 packed tile at 0, canary untouched");
            check(rd(tile_shape, 0, 4) == 256 && rd(tile_shape, 4, 4) == 256 && rd(tile_shape, 8, 4) == 1,
                  "slot 10 64KB_D: standard tile shape is 256x256x1 texels for 16-byte blocks");
            check(count == 9 && rd(entries, 0, 4) == 4 && rd(entries, 4, 2) == 4 && rd(entries, 6, 2) == 1 &&
                      rd(entries, 8, 4) == 6,
                  "slot 10 64KB_D: mip 0 is 4x4x1 tiles at start tile 6");
            check(rd(entries + 12, 0, 4) == 2 && rd(entries + 12, 4, 2) == 2 && rd(entries + 12, 8, 4) == 2 &&
                      rd(entries + 24, 0, 4) == 1 && rd(entries + 24, 8, 4) == 1,
                  "slot 10 64KB_D: mip 1 at tile 2 (2x2 tiles), mip 2 at tile 1");
            bool packed_ok = true;
            for (std::uint32_t m = 3; m < 9; ++m)
                if (rd(entries + m * 12, 8, 4) != 0xffffffffu || rd(entries + m * 12, 0, 4) != 0) packed_ok = false;
            check(packed_ok, "slot 10 64KB_D: packed mips 3..8 report D3D12_PACKED_TILE");
        }
        // 512x512x32 BC7 array, 10 mips, SW_64KB_D: slice-major, 6 tiles per slice; slice 21 mip 0 at tile 128.
        std::uint8_t tiled_array[0x38];
        make_desc(tiled_array, 3, 512, 512, 32, 10, 98, 0x10a);
        void* carray = nullptr;
        check(create(tiled_array, &carray) == S_OK && carray != nullptr, "a tiled array description gets a computer");
        if (carray) {
            const auto* v = *static_cast<void* const* const*>(carray);
            std::uint32_t num_tiles = 999, count = 320;
            std::uint8_t packed_desc[16], tile_shape[12], entries[320 * 12];
            std::memset(packed_desc, 0xcd, sizeof(packed_desc));
            std::memset(tile_shape, 0xcd, sizeof(tile_shape));
            std::memset(entries, 0xcd, sizeof(entries));
            check(reinterpret_cast<Slot10Fn>(v[10])(carray, &num_tiles, packed_desc, tile_shape, &count, 0, entries) ==
                      S_OK && num_tiles == 192 && count == 320,
                  "slot 10 64KB_D array: S_OK, 192 tiles, 320 subresource tilings");
            check(rd(packed_desc, 0, 1) == 2 && rd(packed_desc, 1, 1) == 8 && rd(packed_desc, 4, 4) == 1 &&
                      rd(packed_desc, 8, 4) == 0 && all_bytes(packed_desc + 12, 4, 0xcd) &&
                      rd(tile_shape, 0, 4) == 256 && rd(tile_shape, 4, 4) == 256,
                  "slot 10 64KB_D array: 2 standard / 8 packed mips, 256x256x1 tile shape, canary untouched");
            check(rd(entries, 0, 4) == 2 && rd(entries, 4, 2) == 2 && rd(entries, 8, 4) == 2 &&
                      rd(entries + 12, 8, 4) == 1 && rd(entries + 10 * 12, 8, 4) == 8,
                  "slot 10 64KB_D array: slice 0 at tiles 2 and 1, slice 1 mip 0 at tile 8");
            check(rd(entries + 210 * 12, 0, 4) == 2 && rd(entries + 210 * 12, 8, 4) == 128,
                  "slot 10 64KB_D array: slice 21 mip 0 is 2x2 tiles at start tile 128");
            std::uint32_t first = 210, two = 2;
            std::uint8_t window[2 * 12];
            std::memset(window, 0xcd, sizeof(window));
            check(reinterpret_cast<Slot10Fn>(v[10])(carray, nullptr, nullptr, nullptr, &two, first, window) == S_OK &&
                      two == 2 && rd(window, 8, 4) == 128 && rd(window + 12, 8, 4) == 127,
                  "slot 10 64KB_D array: FirstSubresource 210 returns slice 21 mip 0 (128) and mip 1 (127)");
        }
        // 512x256 BC1, 7 mips, SW_4KB_S: tail from mip 3; mips 2, 1, 0 at bytes 4096, 8192, 24576; 2 tiles total.
        std::uint8_t tiled4k[0x38];
        make_desc(tiled4k, 3, 512, 256, 1, 7, 71, 0x105);
        void* c4k = nullptr;
        check(create(tiled4k, &c4k) == S_OK && c4k != nullptr, "a 4KB_S description gets a computer");
        if (c4k) {
            const auto* v = *static_cast<void* const* const*>(c4k);
            std::uint32_t num_tiles = 999, count = 7;
            std::uint8_t packed_desc[16], tile_shape[12], entries[7 * 12];
            std::memset(packed_desc, 0xcd, sizeof(packed_desc));
            std::memset(tile_shape, 0xcd, sizeof(tile_shape));
            check(reinterpret_cast<Slot10Fn>(v[10])(c4k, &num_tiles, packed_desc, tile_shape, &count, 0, entries) ==
                      S_OK,
                  "slot 10 returns S_OK for a 4KB_S description");
            check(num_tiles == 2 && rd(packed_desc, 0, 1) == 3 && rd(packed_desc, 1, 1) == 4 &&
                      rd(packed_desc, 4, 4) == 1 && rd(packed_desc, 8, 4) == 0 &&
                      all_bytes(packed_desc + 12, 4, 0xcd) && rd(tile_shape, 0, 4) == 0 &&
                      rd(tile_shape, 4, 4) == 0 && rd(tile_shape, 8, 4) == 0,
                  "slot 10 4KB_S: 2 tiles, 3 standard / 4 packed mips, zero tile shape, canary untouched");
            check(count == 7 && rd(entries, 0, 4) == 1 && rd(entries, 8, 4) == 0 &&
                      rd(entries + 3 * 12, 8, 4) == 0xffffffffu,
                  "slot 10 4KB_S: standard mips fit one 64 KiB tile each, mips 3..6 packed");
        }
        // A tiled layout with no modelled swizzle (0x101) is refused without writing.
        std::uint8_t unmodelled[0x38];
        make_desc(unmodelled, 3, 64, 64, 1, 1, 28, 0x101);
        void* cbad = nullptr;
        check(create(unmodelled, &cbad) == S_OK && cbad != nullptr, "an unmodelled layout still gets a computer");
        if (cbad) {
            const auto* v = *static_cast<void* const* const*>(cbad);
            std::uint32_t num_tiles = 999, count = 4;
            std::uint8_t packed_desc[16], tile_shape[12], entries[4 * 12];
            std::memset(packed_desc, 0xcd, sizeof(packed_desc));
            std::memset(tile_shape, 0xcd, sizeof(tile_shape));
            std::memset(entries, 0xcd, sizeof(entries));
            check(reinterpret_cast<Slot10Fn>(v[10])(cbad, &num_tiles, packed_desc, tile_shape, &count, 0, entries) ==
                          kNotImpl &&
                      num_tiles == 999 && count == 4 && all_bytes(packed_desc, 16, 0xcd) &&
                      all_bytes(tile_shape, 12, 0xcd) && all_bytes(entries, sizeof(entries), 0xcd),
                  "slot 10 refuses an unmodelled tiled layout without writing");
        }
    }

    check(create(desc, &computer) == S_OK, "reset the shared computer to the zero description");
    uint32_t count = 0, inout = 0x10;
    uint8_t a[12] = {}, b[12] = {}, list[0xc0] = {};
    check(reinterpret_cast<Slot10Fn>(vtable[10])(computer, &count, a, b, &inout, 0, list) == kNotImpl,
          "slot 10 returns E_NOTIMPL");
    check(count == 0 && inout == 0x10 && all_bytes(a, 12, 0) && all_bytes(b, 12, 0) &&
              all_bytes(list, sizeof(list), 0),
          "slot 10 leaves the caller's zero-filled outputs as they were");
    check(reinterpret_cast<Slot2Fn>(vtable[31])(computer, layout) == kNotImpl, "the last slot (31) is traced too");

    auto release = reinterpret_cast<ReleaseFn>(vtable[1]);
    release(computer);
    release(computer);
    check(reinterpret_cast<Slot2Fn>(vtable[2])(computer, layout) == kNotImpl,
          "the computer stays usable after more Releases than it was handed out");

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
