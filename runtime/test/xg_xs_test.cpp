// Checks the registered xg_xs.dll shim against the call shapes measured in the game executable (runtime/shims/xg_xs.cpp).
//
// Both exports are resolved through rt::shims::find, so this is the table the runtime installs. The checks:
// XGSuggestSwizzleMode returns E_NOTIMPL and leaves the caller's field alone; XGCreateTextureComputer returns S_OK
// with a computer that keeps the description; slot 10 answers the console tiled layouts with the GFX10 tiling
// order (mip tail at offset 0, mips smallest first, slice-major arrays, thick 3D blocks) and refuses other
// descriptions without writing; the other measured slots (1, 2, 8) return without writing what their arguments
// point to.
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "shims.h"

namespace {

using CreateFn = HRESULT(__stdcall*)(const void*, void**);
using SuggestFn = HRESULT(__stdcall*)(const void*, uint32_t, uint32_t*);
using ReleaseFn = ULONG(__stdcall*)(void*);
using Slot2Fn = HRESULT(__stdcall*)(void*, void*);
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

void make_desc(uint8_t* out, uint32_t dimension, uint64_t width, uint32_t height, uint32_t depth_or_array,
               uint32_t mip_levels, uint32_t format, uint32_t layout_word) {
    std::memset(out, 0, 0x38);
    const uint16_t depth16 = static_cast<uint16_t>(depth_or_array);
    const uint16_t mips16 = static_cast<uint16_t>(mip_levels);
    std::memcpy(out + 0, &dimension, 4);
    std::memcpy(out + 16, &width, 8);
    std::memcpy(out + 24, &height, 4);
    std::memcpy(out + 28, &depth16, 2);
    std::memcpy(out + 30, &mips16, 2);
    std::memcpy(out + 32, &format, 4);
    std::memcpy(out + 44, &layout_word, 4);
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
    check(suggest(desc, 0, &mode) == kNotImpl, "XGSuggestSwizzleMode returns E_NOTIMPL");
    check(mode == 0x1234, "XGSuggestSwizzleMode leaves the mode field as the caller set it");

    check(create(desc, nullptr) == E_POINTER, "XGCreateTextureComputer(desc, nullptr) is E_POINTER");
    void* computer = nullptr;
    check(create(desc, &computer) == S_OK, "XGCreateTextureComputer returns S_OK");
    check(computer != nullptr, "XGCreateTextureComputer stores a computer");
    if (!computer) return 1;

    void* const* vtable = *static_cast<void* const* const*>(computer);
    uint8_t layout[0x800];
    std::memset(layout, 0xcd, sizeof(layout));
    check(reinterpret_cast<Slot2Fn>(vtable[2])(computer, layout) == kNotImpl, "slot 2 returns E_NOTIMPL");
    check(all_bytes(layout, sizeof(layout), 0xcd), "slot 2 writes nothing to its output");

    uint8_t dst[64];
    std::memset(dst, 0xcd, sizeof(dst));
    const uint8_t src[64] = {};
    check(reinterpret_cast<Slot8Fn>(vtable[8])(computer, dst, 0, 0, src, 16, 64) == kNotImpl,
          "slot 8 returns E_NOTIMPL");
    check(all_bytes(dst, sizeof(dst), 0xcd), "slot 8 writes nothing to its destination");

    // The zero description is not a tiled layout: slot 10 refuses it without writing.
    uint32_t count = 0, inout = 0x10;
    uint8_t a[12] = {}, b[12] = {}, list[0xc0] = {};
    check(reinterpret_cast<Slot10Fn>(vtable[10])(computer, &count, a, b, &inout, 0, list) == kNotImpl,
          "slot 10 refuses the zero description with E_NOTIMPL");
    check(count == 0 && inout == 0x10 && all_bytes(a, 12, 0) && all_bytes(b, 12, 0) &&
              all_bytes(list, sizeof(list), 0),
          "slot 10 leaves the caller's zero-filled outputs as they were");
    check(reinterpret_cast<Slot2Fn>(vtable[31])(computer, layout) == kNotImpl, "the last slot (31) is traced too");

    // Tiled layouts (0x102 SW_256B_D, 0x105 SW_4KB_S, 0x10a SW_64KB_D): slot 10 reports the console GFX10 order
    // (mip tail at offset 0, mips smallest first, slice-major arrays), checked against the Port of the Americas
    // TTPF cases.
    {
        const auto rd = [](const void* p, std::size_t at, int n) {
            std::uint64_t v = 0;
            std::memcpy(&v, static_cast<const std::uint8_t*>(p) + at, n);
            return v;
        };
        // 1024x1024 BC5 (format 83, 16-byte blocks), 9 mips, SW_64KB_D: tail from mip 3; mips 2, 1, 0 at tiles
        // 1, 2, 6 (1, 4, 16 tiles).
        std::uint8_t tiled64[0x38];
        make_desc(tiled64, 3, 1024, 1024, 1, 9, 83, 0x10a);
        void* c64 = nullptr;
        check(create(tiled64, &c64) == S_OK && c64 != nullptr, "a 64KB_D description gets a computer");
        if (c64) {
            const auto* v = *static_cast<void* const* const*>(c64);
            std::uint32_t num_tiles = 999, entries_count = 16;
            std::uint8_t packed_desc[16], tile_shape[12], entries[16 * 12];
            std::memset(packed_desc, 0xcd, sizeof(packed_desc));
            std::memset(tile_shape, 0xcd, sizeof(tile_shape));
            std::memset(entries, 0xcd, sizeof(entries));
            check(reinterpret_cast<Slot10Fn>(v[10])(c64, &num_tiles, packed_desc, tile_shape, &entries_count, 0,
                                                    entries) == S_OK,
                  "slot 10 returns S_OK for a 64KB_D description");
            check(num_tiles == 22 && rd(packed_desc, 0, 4) == 3 && rd(packed_desc, 4, 4) == 6 &&
                      rd(packed_desc, 8, 4) == 1 && rd(packed_desc, 12, 4) == 0,
                  "slot 10 64KB_D: 22 tiles, 3 standard / 6 packed mips, 1 packed tile at 0");
            check(rd(tile_shape, 0, 4) == 256 && rd(tile_shape, 4, 4) == 256 && rd(tile_shape, 8, 4) == 1,
                  "slot 10 64KB_D: standard tile shape is 256x256x1 texels for 16-byte blocks");
            check(entries_count == 9 && rd(entries, 0, 4) == 4 && rd(entries, 4, 2) == 4 &&
                      rd(entries, 6, 2) == 1 && rd(entries, 8, 4) == 6,
                  "slot 10 64KB_D: mip 0 is 4x4x1 tiles at start tile 6");
            check(rd(entries + 12, 0, 4) == 2 && rd(entries + 12, 4, 2) == 2 && rd(entries + 12, 8, 4) == 2 &&
                      rd(entries + 24, 0, 4) == 1 && rd(entries + 24, 8, 4) == 1,
                  "slot 10 64KB_D: mip 1 at tile 2 (2x2 tiles), mip 2 at tile 1");
            bool packed_ok = true;
            for (std::uint32_t m = 3; m < 9; ++m)
                if (rd(entries + m * 12, 8, 4) != 0xffffffffu || rd(entries + m * 12, 0, 4) != 0) packed_ok = false;
            check(packed_ok, "slot 10 64KB_D: packed mips 3..8 report D3D12_PACKED_TILE");
            // The caller asks for the first subresource past the start; the window is honoured.
            std::uint32_t from = 1, one = 1;
            std::uint8_t window[12];
            std::memset(window, 0xcd, sizeof(window));
            check(reinterpret_cast<Slot10Fn>(v[10])(c64, nullptr, nullptr, nullptr, &one, from, window) == S_OK &&
                      one == 1 && rd(window, 0, 4) == 2 && rd(window, 8, 4) == 2,
                  "slot 10 64KB_D: FirstSubresource 1 returns mip 1 at tile 2");
        }
        // 512x512x32 BC7 array, 10 mips, SW_64KB_D: slice-major, 6 tiles per slice; slice 21 mip 0 at tile 128.
        std::uint8_t tiled_array[0x38];
        make_desc(tiled_array, 3, 512, 512, 32, 10, 98, 0x10a);
        void* carray = nullptr;
        check(create(tiled_array, &carray) == S_OK && carray != nullptr, "a tiled array description gets a computer");
        if (carray) {
            const auto* v = *static_cast<void* const* const*>(carray);
            std::uint32_t num_tiles = 999, array_count = 320;
            std::uint8_t packed_desc[16], tile_shape[12], entries[320 * 12];
            std::memset(entries, 0xcd, sizeof(entries));
            check(reinterpret_cast<Slot10Fn>(v[10])(carray, &num_tiles, packed_desc, tile_shape, &array_count, 0,
                                                    entries) == S_OK &&
                      num_tiles == 192 && array_count == 320,
                  "slot 10 64KB_D array: S_OK, 192 tiles, 320 subresource tilings");
            check(rd(packed_desc, 0, 4) == 2 && rd(packed_desc, 4, 4) == 8 && rd(packed_desc, 8, 4) == 1 &&
                      rd(tile_shape, 0, 4) == 256 && rd(tile_shape, 4, 4) == 256,
                  "slot 10 64KB_D array: 2 standard / 8 packed mips, 256x256x1 tile shape");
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
        // 512x256 BC1 (format 71, 8-byte blocks), 7 mips, SW_4KB_S: tail from mip 3; mips 2, 1, 0 at bytes 4096,
        // 8192, 24576; the 4 KiB block is not a 64 KiB tile, so the shape is zero and each mip fits one tile.
        std::uint8_t tiled4k[0x38];
        make_desc(tiled4k, 3, 512, 256, 1, 7, 71, 0x105);
        void* c4k = nullptr;
        check(create(tiled4k, &c4k) == S_OK && c4k != nullptr, "a 4KB_S description gets a computer");
        if (c4k) {
            const auto* v = *static_cast<void* const* const*>(c4k);
            std::uint32_t num_tiles = 999, four_k_count = 7;
            std::uint8_t packed_desc[16], tile_shape[12], entries[7 * 12];
            std::memset(tile_shape, 0xcd, sizeof(tile_shape));
            check(reinterpret_cast<Slot10Fn>(v[10])(c4k, &num_tiles, packed_desc, tile_shape, &four_k_count, 0,
                                                    entries) == S_OK,
                  "slot 10 returns S_OK for a 4KB_S description");
            check(num_tiles == 2 && rd(packed_desc, 0, 4) == 3 && rd(packed_desc, 4, 4) == 4 &&
                      rd(packed_desc, 8, 4) == 1 && rd(tile_shape, 0, 4) == 0 && rd(tile_shape, 4, 4) == 0 &&
                      rd(tile_shape, 8, 4) == 0,
                  "slot 10 4KB_S: 2 tiles, 3 standard / 4 packed mips, zero tile shape");
            check(four_k_count == 7 && rd(entries, 0, 4) == 1 && rd(entries, 8, 4) == 0 &&
                      rd(entries + 3 * 12, 8, 4) == 0xffffffffu,
                  "slot 10 4KB_S: standard mips fit one 64 KiB tile each, mips 3..6 packed");
        }
        // A tiled word with no modelled swizzle (0x101) is refused without writing.
        std::uint8_t unmodelled[0x38];
        make_desc(unmodelled, 3, 64, 64, 1, 1, 28, 0x101);
        void* cbad = nullptr;
        check(create(unmodelled, &cbad) == S_OK && cbad != nullptr, "an unmodelled layout still gets a computer");
        if (cbad) {
            const auto* v = *static_cast<void* const* const*>(cbad);
            std::uint32_t num_tiles = 999, bad_count = 4;
            std::uint8_t packed_desc[16], tile_shape[12], entries[4 * 12];
            std::memset(packed_desc, 0xcd, sizeof(packed_desc));
            std::memset(tile_shape, 0xcd, sizeof(tile_shape));
            std::memset(entries, 0xcd, sizeof(entries));
            check(reinterpret_cast<Slot10Fn>(v[10])(cbad, &num_tiles, packed_desc, tile_shape, &bad_count, 0,
                                                    entries) == kNotImpl &&
                      num_tiles == 999 && bad_count == 4 && all_bytes(packed_desc, 16, 0xcd) &&
                      all_bytes(tile_shape, 12, 0xcd) && all_bytes(entries, sizeof(entries), 0xcd),
                  "slot 10 refuses an unmodelled tiled layout without writing");
        }
    }

    check(create(desc, &computer) == S_OK, "reset the shared computer to the zero description");
    uint32_t zero_count = 0, zero_inout = 0x10;
    uint8_t zero_a[12] = {}, zero_b[12] = {}, zero_list[0xc0] = {};
    check(reinterpret_cast<Slot10Fn>(vtable[10])(computer, &zero_count, zero_a, zero_b, &zero_inout, 0, zero_list) ==
              kNotImpl &&
              zero_count == 0 && zero_inout == 0x10,
          "slot 10 refuses the reset zero description again");

    auto release = reinterpret_cast<ReleaseFn>(vtable[1]);
    release(computer);
    release(computer);
    check(reinterpret_cast<Slot2Fn>(vtable[2])(computer, layout) == kNotImpl,
          "the computer stays usable after more Releases than it was handed out");

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
