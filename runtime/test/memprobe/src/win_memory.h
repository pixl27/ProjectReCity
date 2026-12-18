#pragma once

// Mémoire Windows des cas P-02 et P-04 : API des placeholders résolue dans kernelbase.dll (comme shims/xmem.cpp,
// donc sans bibliothèque d'import onecore), sections SEC_RESERVE et réservations bornées.

#include <windows.h>

#include <cstdint>

namespace recity::memprobe {

using VirtualAlloc2Fn = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using MapViewOfFile3Fn = PVOID(WINAPI*)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG,
                                         MEM_EXTENDED_PARAMETER*, ULONG);
using UnmapViewOfFile2Fn = BOOL(WINAPI*)(HANDLE, PVOID, ULONG);

struct PlaceholderApi {
    VirtualAlloc2Fn virtual_alloc2 = nullptr;
    MapViewOfFile3Fn map_view3 = nullptr;
    UnmapViewOfFile2Fn unmap_view2 = nullptr;
    bool available() const noexcept { return virtual_alloc2 && map_view3 && unmap_view2; }

    static const PlaceholderApi& get() {
        static const PlaceholderApi api = [] {
            PlaceholderApi a;
            if (const HMODULE k = GetModuleHandleW(L"kernelbase.dll")) {
                a.virtual_alloc2 = reinterpret_cast<VirtualAlloc2Fn>(
                    reinterpret_cast<void*>(GetProcAddress(k, "VirtualAlloc2")));
                a.map_view3 = reinterpret_cast<MapViewOfFile3Fn>(
                    reinterpret_cast<void*>(GetProcAddress(k, "MapViewOfFile3")));
                a.unmap_view2 = reinterpret_cast<UnmapViewOfFile2Fn>(
                    reinterpret_cast<void*>(GetProcAddress(k, "UnmapViewOfFile2")));
            }
            return a;
        }();
        return api;
    }
};

// Réserve un placeholder de `bytes` dont la fin est <= highest_end + 1. nullptr si impossible.
inline void* reserve_placeholder_below(std::uint64_t bytes, std::uint64_t highest_end) {
    const PlaceholderApi& api = PlaceholderApi::get();
    if (!api.available() || bytes == 0) return nullptr;
    MEM_ADDRESS_REQUIREMENTS req{};
    req.HighestEndingAddress = reinterpret_cast<PVOID>(static_cast<ULONG_PTR>(highest_end));
    MEM_EXTENDED_PARAMETER param{};
    param.Type = MemExtendedParameterAddressRequirements;
    param.Pointer = &req;
    return api.virtual_alloc2(GetCurrentProcess(), nullptr, static_cast<SIZE_T>(bytes),
                              MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, &param, 1);
}

// Plus grande réservation contiguë (pas de 64 Kio) qui finit sous highest_end + 1, au plus `cap` octets.
// Recherche par dichotomie ; chaque essai est libéré aussitôt. `base` reçoit l'adresse du meilleur essai.
inline std::uint64_t largest_reservation(std::uint64_t highest_end, std::uint64_t cap, std::uint64_t* base) {
    constexpr std::uint64_t step = 64 * 1024;
    std::uint64_t lo = 0, hi = cap / step;   // en pas de 64 Kio : lo réussit toujours (0), on cherche le max
    std::uint64_t best_base = 0;
    while (lo < hi) {
        const std::uint64_t mid = lo + (hi - lo + 1) / 2;
        if (void* p = reserve_placeholder_below(mid * step, highest_end)) {
            best_base = reinterpret_cast<std::uint64_t>(p);
            VirtualFree(p, 0, MEM_RELEASE);
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    if (base) *base = best_base;
    return lo * step;
}

// Section anonyme SEC_RESERVE (même schéma que XMemAllocatePhysicalPages) avec sa vue linéaire.
struct Section {
    HANDLE handle = nullptr;
    void* view = nullptr;
    std::uint64_t bytes = 0;

    bool create(std::uint64_t size, bool commit) {
        handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                    static_cast<DWORD>(size >> 32), static_cast<DWORD>(size), nullptr);
        if (!handle) return false;
        view = MapViewOfFile(handle, FILE_MAP_WRITE, 0, 0, 0);
        if (!view) return false;
        bytes = size;
        return !commit || VirtualAlloc(view, static_cast<SIZE_T>(size), MEM_COMMIT, PAGE_READWRITE) != nullptr;
    }
    ~Section() {
        if (view) UnmapViewOfFile(view);
        if (handle) CloseHandle(handle);
    }
    Section() = default;
    Section(const Section&) = delete;
    Section& operator=(const Section&) = delete;
};

// Une seconde vue de 64 Kio d'une section, posée dans un placeholder à une autre adresse (le schéma d'une page
// physique mappée par XMemMapPhysicalPages).
struct PlaceholderView {
    void* address = nullptr;
    bool map(const Section& s, std::uint64_t offset) {
        const PlaceholderApi& api = PlaceholderApi::get();
        if (!api.available()) return false;
        void* slot = api.virtual_alloc2(GetCurrentProcess(), nullptr, 64 * 1024, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER,
                                        PAGE_NOACCESS, nullptr, 0);
        if (!slot) return false;
        address = api.map_view3(s.handle, GetCurrentProcess(), slot, offset, 64 * 1024, MEM_REPLACE_PLACEHOLDER,
                                PAGE_READWRITE, nullptr, 0);
        if (!address) VirtualFree(slot, 0, MEM_RELEASE);
        return address != nullptr;
    }
    ~PlaceholderView() {
        if (!address) return;
        const PlaceholderApi& api = PlaceholderApi::get();
        api.unmap_view2(GetCurrentProcess(), address, MEM_PRESERVE_PLACEHOLDER);
        VirtualFree(address, 0, MEM_RELEASE);
    }
    PlaceholderView() = default;
    PlaceholderView(const PlaceholderView&) = delete;
    PlaceholderView& operator=(const PlaceholderView&) = delete;
};

}  // namespace recity::memprobe
