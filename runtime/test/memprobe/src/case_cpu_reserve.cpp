// P-02 Réservation CPU (porte LOW4G, mesure S_cpu). Sans Vulkan.
// Plus grande plage contiguë réservable en placeholder (pas de 64 Kio) sous 4 Gio, puis sous la limite de fenêtre
// lue par P-01 (min(maxBufferSize, sparseAddressSpaceSize), 1 Tio si inconnue). Chaque essai est libéré aussitôt.
#include "cases.h"
#include "win_memory.h"

namespace recity::memprobe {

int case_p02(const ChildArgs& args, VkContext*, CaseOutput& out) {
    if (!PlaceholderApi::get().available()) {
        out.note = "VirtualAlloc2 / MapViewOfFile3 absents";
        return exit_unsupported;
    }
    constexpr std::uint64_t kLow4g = std::uint64_t{1} << 32;
    const std::uint64_t limit = args.window_limit ? args.window_limit : (std::uint64_t{1} << 40);
    std::uint64_t low_base = 0, cpu_base = 0;
    const std::uint64_t low4g = largest_reservation(kLow4g - 1, kLow4g, &low_base);
    const std::uint64_t s_cpu = largest_reservation(limit - 1, limit, &cpu_base);
    out.values.field("low4g_bytes", low4g).field("low4g_base", low_base).field("s_cpu", s_cpu)
        .field("s_cpu_base", cpu_base).field("window_limit", limit);
    out.check("low4g_at_least_512MiB", low4g >= kLow4gMinBytes);
    return out.all_checks_ok() ? exit_pass : exit_fail;
}

}  // namespace recity::memprobe
