#pragma once

// Table des cas de sonde (cahier de tests de l'Étape 1) et contrat d'un cas exécuté dans un enfant.
//
// Un cas reçoit ses arguments et, s'il en a besoin, un VkContext neuf ; il remplit `values` (un objet JSON) et
// `checks`, puis rend un code de sortie : 0 PASS, 1 FAIL, 2 UNSUPPORTED, 3 SETUP_ERROR, 4 SKIPPED_RESOURCE.
// Tout autre code, une exception ou un délai dépassé vaut CRASH côté parent.

#include <memprobe/memory_plan.h>

#include "json_writer.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace recity::memprobe {

class VkContext;

enum ExitCode : int {
    exit_pass = 0,
    exit_fail = 1,
    exit_unsupported = 2,
    exit_setup_error = 3,
    exit_skipped_resource = 4,
};

struct ChildArgs {
    std::uint32_t gpu = 0;
    std::uint32_t run = 1;
    std::uint64_t seed = 0;
    bool allow_large = false;
    std::uint64_t window_limit = 0;   // min(maxBufferSize, sparseAddressSpaceSize) lu par P-01 ; 0 inconnu
};

struct CaseOutput {
    JsonWriter values;                               // objet ouvert par l'enfant avant l'appel, fermé après
    std::vector<std::pair<std::string, bool>> checks;
    std::string note;                                // une ligne lisible (raison d'un FAIL, d'un UNSUPPORTED…)

    void check(std::string_view name, bool ok) { checks.emplace_back(std::string(name), ok); }
    bool all_checks_ok() const {
        for (const auto& c : checks)
            if (!c.second) return false;
        return true;
    }
};

using CaseFn = int (*)(const ChildArgs&, VkContext*, CaseOutput&);

// Cas non encore écrits : SETUP_ERROR, donc un rapport qui en contient un est invalide (aucune décision publiée).
inline int not_implemented(const ChildArgs&, VkContext*, CaseOutput& out) {
    out.note = "cas non implémenté dans ce squelette";
    return exit_setup_error;
}

// case_capabilities.cpp
int case_p01(const ChildArgs&, VkContext*, CaseOutput&);
// case_cpu_reserve.cpp
int case_p02(const ChildArgs&, VkContext*, CaseOutput&);
// case_import.cpp
int case_p03(const ChildArgs&, VkContext*, CaseOutput&);
int case_p04(const ChildArgs&, VkContext*, CaseOutput&);
int case_p04b(const ChildArgs&, VkContext*, CaseOutput&);
int case_p05(const ChildArgs&, VkContext*, CaseOutput&);
int case_p11(const ChildArgs&, VkContext*, CaseOutput&);
int case_p13(const ChildArgs&, VkContext*, CaseOutput&);
int case_p14(const ChildArgs&, VkContext*, CaseOutput&);
// case_sparse.cpp
int case_p06(const ChildArgs&, VkContext*, CaseOutput&);
int case_p07(const ChildArgs&, VkContext*, CaseOutput&);
int case_p08(const ChildArgs&, VkContext*, CaseOutput&);
int case_p09(const ChildArgs&, VkContext*, CaseOutput&);
int case_p10(const ChildArgs&, VkContext*, CaseOutput&);
// case_images.cpp
int case_p12(const ChildArgs&, VkContext*, CaseOutput&);

struct CaseInfo {
    std::string_view name;    // "P-04b"
    CaseId id;
    CaseFn fn;
    unsigned timeout_s;       // 30, ou 180 pour les cas lourds
    bool needs_vulkan;
    bool large;               // demande --allow-large, sinon SKIPPED_RESOURCE
};

// Ordre d'exécution : P-01 d'abord (limites passées aux suivants), P-02 ensuite, P-11 avant les autres imports
// (cahier, ligne Wine NVIDIA), puis le reste.
inline constexpr CaseInfo kCases[] = {
    {"P-01", CaseId::p01, case_p01, 30, true, false},
    {"P-02", CaseId::p02, case_p02, 30, false, false},
    {"P-11", CaseId::p11, case_p11, 30, true, false},
    {"P-03", CaseId::p03, case_p03, 30, true, false},
    {"P-04", CaseId::p04, case_p04, 30, true, false},
    {"P-04b", CaseId::p04b, case_p04b, 30, true, false},
    {"P-05", CaseId::p05, case_p05, 180, true, true},
    {"P-06", CaseId::p06, case_p06, 30, true, false},
    {"P-07", CaseId::p07, case_p07, 30, true, false},
    {"P-08", CaseId::p08, case_p08, 30, true, false},
    {"P-09", CaseId::p09, case_p09, 30, true, false},
    {"P-10", CaseId::p10, case_p10, 30, true, false},
    {"P-12", CaseId::p12, case_p12, 180, true, true},
    {"P-13", CaseId::p13, case_p13, 180, true, false},
    {"P-14", CaseId::p14, case_p14, 180, true, true},
};

inline const CaseInfo* find_case(std::string_view name) {
    for (const CaseInfo& c : kCases)
        if (c.name == name) return &c;
    return nullptr;
}

}  // namespace recity::memprobe
