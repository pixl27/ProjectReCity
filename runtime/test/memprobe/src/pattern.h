#pragma once

// Motif de test du cahier (« Données de test ») : un mot de 64 bits par offset, xorshift64 de (graine ^ offset).
// Doit rester identique à pattern() de glsl/bda_read.comp et glsl/bda_write.comp.

#include <cstddef>
#include <cstdint>

namespace recity::memprobe {

inline std::uint64_t pattern(std::uint64_t seed, std::uint64_t offset) noexcept {
    std::uint64_t x = seed ^ offset;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return x == 0 ? 0x9E3779B97F4A7C15ull : x;
}

// `bytes` multiple de 8 ; `base_offset` = offset en octets du premier mot dans la zone testée.
inline void fill_pattern(void* p, std::uint64_t bytes, std::uint64_t seed, std::uint64_t base_offset = 0) noexcept {
    auto* w = static_cast<volatile std::uint64_t*>(p);
    for (std::uint64_t i = 0; i < bytes / 8; ++i) w[i] = pattern(seed, base_offset + i * 8);
}

struct PatternCheck {
    std::uint64_t mismatches = 0;
    std::uint64_t first_bad_offset = UINT64_MAX;   // relatif à la zone (base_offset compris)
    std::uint64_t expected = 0, got = 0;           // pour le premier mot faux
};

inline PatternCheck check_pattern(const void* p, std::uint64_t bytes, std::uint64_t seed,
                                  std::uint64_t base_offset = 0) noexcept {
    PatternCheck c;
    const auto* w = static_cast<const volatile std::uint64_t*>(p);
    for (std::uint64_t i = 0; i < bytes / 8; ++i) {
        const std::uint64_t offset = base_offset + i * 8;
        const std::uint64_t want = pattern(seed, offset);
        const std::uint64_t have = w[i];
        if (have == want) continue;
        if (c.mismatches++ == 0) {
            c.first_bad_offset = offset;
            c.expected = want;
            c.got = have;
        }
    }
    return c;
}

}  // namespace recity::memprobe
