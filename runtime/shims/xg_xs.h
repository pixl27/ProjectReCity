// xg_xs.dll shim shared state: the texture computer's slot 8 writes into the title's pages, and the Vulkan device
// that placed a linear texture on those pages (Xbox device slot 133, layout 0x100) copies them into its VkImage
// again. The hook lives in an inline function so every translation unit of one final image shares the one variable
// without linking xg_xs.cpp into the device tests.
#pragma once
#include <atomic>
#include <cstdint>

namespace rt::xg_xs {

// Called after slot 8 copies `size` bytes into the title's pages at `destination + offset` (a linear subresource
// offset inside the texture the computer describes). `destination` is the pointer the title passed.
using HostWriteHook = void (*)(const void* destination, std::uint64_t offset, std::uint32_t size);

inline std::atomic<HostWriteHook>& host_write_hook() {
    static std::atomic<HostWriteHook> hook{nullptr};
    return hook;
}

inline void set_host_write_hook(HostWriteHook hook) {
    host_write_hook().store(hook, std::memory_order_release);
}

}  // namespace rt::xg_xs
