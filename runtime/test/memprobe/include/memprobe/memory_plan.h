#pragma once

// decide_memory_plan : rapport de vk_memory_probe -> plan mémoire de la CVW (cahier de tests de l'Étape 1,
// section « Règles de décision »). Fonction pure : ni Windows, ni Vulkan, ni E/S. Toutes les tailles sont en octets.
// Signatures puis corps (section « Définitions ») dans ce seul en-tête, pour une promotion telle quelle vers
// runtime/src/memory_plan.h à l'Étape 2.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <string_view>

namespace recity::memprobe {

// ---- Constantes du cahier ----------------------------------------------------------------------------------------

inline constexpr std::uint64_t kKiB = 1024, kMiB = kKiB * 1024, kGiB = kMiB * 1024;
inline constexpr std::uint64_t kPageBytes = 64 * kKiB;                // granularité de la fenêtre
inline constexpr std::uint64_t kDefaultRequiredWindow = 4 * kGiB;     // S_req provisoire
inline constexpr std::uint64_t kLow4gMinBytes = 512 * kMiB;           // porte LOW4G
inline constexpr std::uint64_t kMaxSegmentBytes = 2 * kGiB;           // repli (b)
inline constexpr std::uint64_t kReviewBelowBytes = 2 * kGiB;          // S_eff < 2 Gio : revue manuelle
inline constexpr std::uint32_t kAllocBudgetMin = 2048;                // drapeau ALLOC_BUDGET
inline constexpr double kBindSlowP95Ms = 2.0;                         // drapeau BIND_SLOW (lot de 64)
inline constexpr std::uint32_t kVendorNvidia = 0x10DE;
inline constexpr int kSchemaVersion = 1;
inline constexpr std::size_t kMaxRuns = 3;

// ---- Rapport ---------------------------------------------------------------------------------------------------

enum class Verdict : std::uint8_t {
    pass, fail, unsupported, setup_error, skipped_resource, crash, unstable,
};

enum class CaseId : std::uint8_t {
    p01, p02, p03, p04, p04b, p05, p06, p07, p08, p09, p10, p11, p12, p13, p14,
    count,
};
inline constexpr std::size_t kCaseCount = static_cast<std::size_t>(CaseId::count);

struct CaseResult {
    std::array<Verdict, kMaxRuns> runs{};
    std::uint8_t run_count = 0;              // 0 : cas non exécuté
};

struct Platform {
    std::uint32_t vendor_id = 0;
    std::uint32_t device_id = 0;
    std::uint32_t driver_version = 0;        // brut, tel que VkPhysicalDeviceProperties le donne
    bool windows = false;                    // vrai aussi sous Wine (l'exécutable est Windows)
    bool wine = false;
    int overcommit = -1;                     // vm.overcommit_memory sous Wine ; -1 inconnu
};

struct ProbeLimits {                         // P-01
    bool external_memory_host = false;
    std::uint64_t min_imported_host_pointer_alignment = 0;
    bool sparse_binding = false;
    bool sparse_residency_buffer = false;
    bool sparse_residency_aliased = false;
    bool residency_non_resident_strict = false;
    std::uint64_t max_buffer_size = 0;
    std::uint64_t sparse_address_space_size = 0;
    std::uint64_t max_memory_allocation_size = 0;
    std::uint32_t max_memory_allocation_count = 0;
};

enum class ImportUncommitted : std::uint8_t { unknown, ok, refused, crash };   // P-04b

struct ProbeMeasures {                       // valeurs consolidées (min des tailles, médiane des latences)
    std::uint64_t low4g_bytes = 0;           // P-02
    std::uint64_t s_cpu = 0;                 // P-02
    std::uint64_t s_gpu = 0;                 // P-06 ; 0 si non mesuré
    ImportUncommitted import_uncommitted = ImportUncommitted::unknown;
    std::optional<bool> trunc32;             // P-05 ; absent si le cas 4 Gio + 64 Kio n'a pas tourné
    std::optional<double> bind_p95_64_ms;    // P-10
    std::optional<bool> poison;              // P-11
    std::optional<bool> img4g;               // P-12
    std::optional<std::uint32_t> max_live_allocations;   // P-13
    std::optional<std::uint64_t> max_import_total;       // P-14
};

struct ProbeReport {
    int schema = kSchemaVersion;
    Platform platform;
    ProbeLimits limits;
    ProbeMeasures measures;
    std::array<CaseResult, kCaseCount> cases{};
};

// ---- Décision --------------------------------------------------------------------------------------------------

enum class MemoryPath : std::uint8_t {
    invalid_report,                          // un SETUP_ERROR : aucune décision
    blocked,                                 // LOW4G fausse
    plan_a,                                  // zéro copie
    a_sparse,                                // repli (a), fenêtre sparse device-local
    a_nonsparse,                             // repli (a), buffer device-local ordinaire
};

enum Flag : std::uint32_t {
    flag_trunc32 = 1u << 0,
    flag_poison = 1u << 1,
    flag_img4g = 1u << 2,
    flag_alloc_budget = 1u << 3,
    flag_bind_slow = 1u << 4,
    flag_commit_first = 1u << 5,
    flag_wine_overcommit = 1u << 6,
    flag_review = 1u << 7,                   // à revoir avant publication (S_eff < 2 Gio en mode segmenté)
};

struct Gates {
    bool ext = false, imp = false, spr = false, spi = false, low4g = false;
};

struct MemoryPlan {
    MemoryPath path = MemoryPath::invalid_report;
    Gates gates;
    bool segmented = false;                  // repli (b)
    std::uint64_t s_gpu = 0, s_cpu = 0, s_eff = 0, s_req = 0;
    std::uint64_t segment_bytes = 0;         // 0 si non segmenté
    std::uint64_t segment_stride = 0;        // segment_bytes / 2
    std::uint32_t flags = 0;                 // combinaison de Flag
};

// Verdict consolidé : celui des exécutions s'il est le même pour toutes, sinon unstable ; non exécuté -> fail.
inline Verdict consolidate(const CaseResult& result) noexcept;

// Seul pass compte comme réussi ; unstable, crash et setup_error valent fail.
inline bool passes(const ProbeReport& report, CaseId id) noexcept;

// Vrai si une exécution d'un cas quelconque a rendu setup_error.
inline bool has_setup_error(const ProbeReport& report) noexcept;

// Les cinq portes (EXT, IMP, SPR, SPI, LOW4G).
inline Gates evaluate_gates(const ProbeReport& report) noexcept;

// S_gpu (P-06 si SPR, sinon min(maxBufferSize, maxMemoryAllocationSize)), puis S_eff = min(S_gpu, S_cpu)
// arrondi au multiple de 64 Kio inférieur.
inline std::uint64_t window_gpu_bytes(const ProbeReport& report, bool spr) noexcept;
inline std::uint64_t effective_window(const ProbeReport& report, bool spr) noexcept;

// S_req = max(4 Gio, ceil_Gio(1,25 * F), fixed_end_gib Gio). footprint_f = 0 : F inconnu (valeur provisoire).
inline std::uint64_t required_window(std::uint64_t footprint_f, std::uint64_t fixed_end_gib = 0) noexcept;

// Segment du repli (b) : plus grande puissance de 2 <= min(2 Gio, s_eff) ; 0 si s_eff < 64 Kio.
inline std::uint64_t segment_bytes_for(std::uint64_t s_eff) noexcept;

// L'algorithme du cahier, étapes 1 à 5, dans cet ordre.
inline MemoryPlan decide_memory_plan(const ProbeReport& report,
                              std::uint64_t s_req = kDefaultRequiredWindow) noexcept;

inline std::string_view to_string(MemoryPath path) noexcept;
inline std::string_view flag_name(Flag flag) noexcept;      // "TRUNC32", "POISON", …

// ---- Définitions ---------------------------------------------------------------------------------------------

namespace detail {

inline constexpr std::size_t index(CaseId id) noexcept { return static_cast<std::size_t>(id); }

// Minimum de deux limites où 0 veut dire « inconnue » : une limite inconnue ne borne rien.
inline constexpr std::uint64_t min_known(std::uint64_t a, std::uint64_t b) noexcept {
    if (a == 0) return b;
    if (b == 0) return a;
    return std::min(a, b);
}

inline constexpr std::uint64_t round_down(std::uint64_t v, std::uint64_t step) noexcept { return v / step * step; }

// Arrondi au multiple supérieur, saturé à la plus grande valeur multiple de `step`.
inline constexpr std::uint64_t round_up_saturating(std::uint64_t v, std::uint64_t step) noexcept {
    const std::uint64_t top = round_down(UINT64_MAX, step);
    return v > top ? top : (v + step - 1) / step * step;
}

inline constexpr bool nvidia_windows_driver(const Platform& p) noexcept {
    return p.vendor_id == kVendorNvidia && p.windows && !p.wine;   // sous Wine, c'est le pilote Linux
}

}  // namespace detail

inline Verdict consolidate(const CaseResult& result) noexcept {
    const std::size_t n = std::min<std::size_t>(result.run_count, kMaxRuns);
    if (n == 0) return Verdict::fail;
    for (std::size_t i = 1; i < n; ++i)
        if (result.runs[i] != result.runs[0]) return Verdict::unstable;
    return result.runs[0];
}

inline bool passes(const ProbeReport& report, CaseId id) noexcept {
    if (id == CaseId::count) return false;
    return consolidate(report.cases[detail::index(id)]) == Verdict::pass;
}

inline bool has_setup_error(const ProbeReport& report) noexcept {
    for (const CaseResult& c : report.cases) {
        const std::size_t n = std::min<std::size_t>(c.run_count, kMaxRuns);
        for (std::size_t i = 0; i < n; ++i)
            if (c.runs[i] == Verdict::setup_error) return true;
    }
    return false;
}

inline Gates evaluate_gates(const ProbeReport& report) noexcept {
    const ProbeLimits& l = report.limits;
    const std::uint64_t align = l.min_imported_host_pointer_alignment;
    Gates g;
    g.ext = passes(report, CaseId::p01) && l.external_memory_host && align != 0 && std::has_single_bit(align) &&
            align <= kPageBytes;
    g.imp = g.ext && passes(report, CaseId::p04);
    g.spr = l.sparse_binding && l.sparse_residency_buffer && passes(report, CaseId::p07);
    g.spi = g.spr && passes(report, CaseId::p08) && passes(report, CaseId::p09);
    g.low4g = passes(report, CaseId::p02) && report.measures.low4g_bytes >= kLow4gMinBytes;
    return g;
}

inline std::uint64_t window_gpu_bytes(const ProbeReport& report, bool spr) noexcept {
    if (spr && passes(report, CaseId::p06) && report.measures.s_gpu != 0) return report.measures.s_gpu;
    return detail::min_known(report.limits.max_buffer_size, report.limits.max_memory_allocation_size);
}

inline std::uint64_t effective_window(const ProbeReport& report, bool spr) noexcept {
    const std::uint64_t gpu = window_gpu_bytes(report, spr);
    const std::uint64_t cpu = report.measures.s_cpu;
    if (gpu == 0 || cpu == 0) return 0;   // une taille inconnue ne donne aucune fenêtre
    return detail::round_down(std::min(gpu, cpu), kPageBytes);
}

inline std::uint64_t required_window(std::uint64_t footprint_f, std::uint64_t fixed_end_gib) noexcept {
    // ceil(1,25 * F) sans débordement : F + ceil(F / 4), saturé.
    const std::uint64_t quarter = footprint_f / 4 + (footprint_f % 4 != 0 ? 1 : 0);
    const std::uint64_t scaled = footprint_f > UINT64_MAX - quarter ? UINT64_MAX : footprint_f + quarter;
    const std::uint64_t from_f = detail::round_up_saturating(scaled, kGiB);
    const std::uint64_t from_fixed = fixed_end_gib > UINT64_MAX / kGiB ? detail::round_down(UINT64_MAX, kGiB)
                                                                        : fixed_end_gib * kGiB;
    return std::max({kDefaultRequiredWindow, from_f, from_fixed});
}

inline std::uint64_t segment_bytes_for(std::uint64_t s_eff) noexcept {
    // Puissance de 2 : le traducteur choisit le segment par va >> log2(pas). Un pas d'au moins 64 Kio impose un
    // segment d'au moins 128 Kio.
    const std::uint64_t cap = std::min(kMaxSegmentBytes, s_eff);
    if (cap < 2 * kPageBytes) return 0;
    return std::bit_floor(cap);
}

inline MemoryPlan decide_memory_plan(const ProbeReport& report, std::uint64_t s_req) noexcept {
    MemoryPlan plan;
    plan.s_req = s_req;

    // 1. Rapport invalide.
    if (report.schema != kSchemaVersion || has_setup_error(report)) {
        plan.path = MemoryPath::invalid_report;
        return plan;
    }

    // 2. LOW4G : rien d'autre n'est évalué.
    const Gates gates = evaluate_gates(report);
    plan.s_cpu = report.measures.s_cpu;
    if (!gates.low4g) {
        plan.path = MemoryPath::blocked;
        plan.gates.low4g = false;
        return plan;
    }
    plan.gates = gates;

    // 3. Chemin mémoire.
    if (gates.spr && gates.imp && gates.spi)
        plan.path = MemoryPath::plan_a;
    else if (gates.spr)
        plan.path = MemoryPath::a_sparse;
    else
        plan.path = MemoryPath::a_nonsparse;

    // 4. Adressage.
    plan.s_gpu = window_gpu_bytes(report, gates.spr);
    plan.s_eff = effective_window(report, gates.spr);
    if (plan.s_eff < s_req) {
        plan.segmented = true;
        plan.segment_bytes = segment_bytes_for(plan.s_eff);
        plan.segment_stride = plan.segment_bytes / 2;
        if (plan.s_eff < kReviewBelowBytes) plan.flags |= flag_review;   // couvre aussi segment_bytes == 0
    }

    // 5. Drapeaux : ils ne changent ni le chemin ni l'adressage.
    const Platform& p = report.platform;
    const ProbeMeasures& m = report.measures;
    if (m.trunc32 ? *m.trunc32 : detail::nvidia_windows_driver(p)) plan.flags |= flag_trunc32;
    if (m.poison.value_or(false)) plan.flags |= flag_poison;
    if (m.img4g ? *m.img4g : detail::nvidia_windows_driver(p)) plan.flags |= flag_img4g;
    if (m.max_live_allocations && *m.max_live_allocations < kAllocBudgetMin) plan.flags |= flag_alloc_budget;
    if (m.bind_p95_64_ms && *m.bind_p95_64_ms > kBindSlowP95Ms) plan.flags |= flag_bind_slow;
    if (m.import_uncommitted == ImportUncommitted::refused || m.import_uncommitted == ImportUncommitted::crash)
        plan.flags |= flag_commit_first;
    if (p.wine && m.s_cpu < s_req && p.overcommit != 1) plan.flags |= flag_wine_overcommit;
    return plan;
}

inline std::string_view to_string(MemoryPath path) noexcept {
    switch (path) {
    case MemoryPath::invalid_report: return "invalid_report";
    case MemoryPath::blocked: return "blocked";
    case MemoryPath::plan_a: return "plan_a";
    case MemoryPath::a_sparse: return "a_sparse";
    case MemoryPath::a_nonsparse: return "a_nonsparse";
    }
    return "";
}

inline std::string_view flag_name(Flag flag) noexcept {
    switch (flag) {
    case flag_trunc32: return "TRUNC32";
    case flag_poison: return "POISON";
    case flag_img4g: return "IMG4G";
    case flag_alloc_budget: return "ALLOC_BUDGET";
    case flag_bind_slow: return "BIND_SLOW";
    case flag_commit_first: return "COMMIT_FIRST";
    case flag_wine_overcommit: return "WINE_OVERCOMMIT";
    case flag_review: return "REVIEW";
    }
    return "";
}

}  // namespace recity::memprobe
