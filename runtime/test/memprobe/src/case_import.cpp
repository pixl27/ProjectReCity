// Imports de mémoire hôte (VK_EXT_external_memory_host).
//   Écrits : P-03 (VirtualAlloc), P-04 (vue de section + seconde vue en placeholder, porte IMP), P-04b (section non
//   engagée), P-05 (taille d'import, drapeau TRUNC32), P-11 (contamination après un import refusé), P-13 (budget
//   d'allocations, drapeau ALLOC_BUDGET), P-14 (volume importable total).
#include "cases.h"
#include "pattern.h"
#include "vk_context.h"
#include "win_memory.h"

#include <windows.h>

#include <memory>
#include <string>
#include <vector>

namespace recity::memprobe {

namespace {

constexpr std::uint64_t kRegion = 64ull << 20;   // 64 Mio, comme le cahier
constexpr std::uint64_t kPage = 64 * 1024;

bool import_alignment_ok(const VkContext& vk, CaseOutput& out) {
    const std::uint64_t a = vk.caps.min_imported_host_pointer_alignment;
    if (!vk.caps.external_memory_host) { out.note = "VK_EXT_external_memory_host absente"; return false; }
    if (a == 0 || a > kPage) { out.note = "alignement d'import > 64 Kio : " + std::to_string(a); return false; }
    return true;
}

// Les trois vérifications de P-03 et P-04 sur un buffer importé de `kRegion` octets.
//   cpu_to_gpu_bda  : motif écrit par le CPU (write_cpu), relu par le GPU à l'adresse BDA de l'import ;
//   cpu_to_gpu_copy : même motif copié par le moteur de copie vers un buffer device-local, relu par BDA ;
//   gpu_to_cpu_bda  : motif écrit par le GPU par BDA, relu par le CPU (check_cpu) après la fence.
template <class WriteCpu, class CheckCpu>
void three_checks(VkContext& vk, const Buffer& imported, std::uint64_t seed, CaseOutput& out, WriteCpu write_cpu,
                  CheckCpu check_cpu) {
    write_cpu(seed);
    BdaCheck bda{};
    const VkResult r1 = vk.bda_read(imported.address, kRegion, seed, bda);
    out.check("cpu_to_gpu_bda", r1 == VK_SUCCESS && bda.mismatches == 0);
    out.values.field("cpu_to_gpu_bda_mismatches", bda.mismatches);

    Buffer device_local;
    BdaCheck copied{};
    VkResult r2 = vk.create_buffer(kRegion, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, device_local);
    if (r2 == VK_SUCCESS) r2 = vk.copy(imported.buffer, device_local.buffer, kRegion);
    if (r2 == VK_SUCCESS) r2 = vk.bda_read(device_local.address, kRegion, seed, copied);
    vk.destroy(device_local);
    out.check("cpu_to_gpu_copy", r2 == VK_SUCCESS && copied.mismatches == 0);
    out.values.field("cpu_to_gpu_copy_mismatches", copied.mismatches);

    const std::uint64_t seed2 = seed ^ 0xA5A5A5A5A5A5A5A5ull;
    const VkResult r3 = vk.bda_write(imported.address, kRegion, seed2);
    const std::uint64_t bad = r3 == VK_SUCCESS ? check_cpu(seed2) : ~0ull;
    out.check("gpu_to_cpu_bda", r3 == VK_SUCCESS && bad == 0);
    out.values.field("gpu_to_cpu_bda_mismatches", bad);
}

}  // namespace

// P-03 Import VirtualAlloc (référence) : 64 Mio VirtualAlloc(MEM_COMMIT).
int case_p03(const ChildArgs& args, VkContext* vk, CaseOutput& out) {
    if (!import_alignment_ok(*vk, out)) return exit_unsupported;
    void* host = VirtualAlloc(nullptr, kRegion, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!host) { out.note = "VirtualAlloc"; return exit_skipped_resource; }
    Buffer imported;
    std::uint32_t bits = 0;
    const VkResult r = vk->import_host_buffer(host, kRegion, imported, &bits);
    out.values.field("bytes", kRegion).field("memory_type_bits", bits).field("import_result", vk_result_name(r));
    out.check("import", r == VK_SUCCESS);
    if (r == VK_SUCCESS) {
        out.values.field("memory_type", imported.memory_type);
        three_checks(*vk, imported, args.seed, out,
                     [&](std::uint64_t s) { fill_pattern(host, kRegion, s); },
                     [&](std::uint64_t s) { return check_pattern(host, kRegion, s).mismatches; });
    }
    vk->destroy(imported);
    VirtualFree(host, 0, MEM_RELEASE);
    return out.all_checks_ok() ? exit_pass : exit_fail;
}

// P-04 Import d'une vue de section (porte IMP) : section SEC_RESERVE de 64 Mio, vue linéaire engagée en entier puis
// importée (schéma de xmem.cpp), seconde vue de la page 5 posée dans un placeholder. Le CPU écrit la page 5 par la
// seconde vue, le GPU doit la lire par l'import ; le GPU écrit, le CPU relit aussi la page 5 par la seconde vue.
int case_p04(const ChildArgs& args, VkContext* vk, CaseOutput& out) {
    if (!import_alignment_ok(*vk, out)) return exit_unsupported;
    if (!PlaceholderApi::get().available()) { out.note = "API des placeholders absente"; return exit_unsupported; }
    Section section;
    if (!section.create(kRegion, true)) { out.note = "section de 64 Mio"; return exit_skipped_resource; }
    constexpr std::uint64_t kAliasPage = 5;
    PlaceholderView alias;
    if (!alias.map(section, kAliasPage * kPage)) { out.note = "MapViewOfFile3 dans un placeholder"; return exit_setup_error; }
    Buffer imported;
    std::uint32_t bits = 0;
    const VkResult r = vk->import_host_buffer(section.view, kRegion, imported, &bits);
    out.values.field("bytes", kRegion).field("memory_type_bits", bits).field("import_result", vk_result_name(r));
    out.check("import", r == VK_SUCCESS);
    if (r == VK_SUCCESS) {
        out.values.field("memory_type", imported.memory_type);
        auto* base = static_cast<std::uint8_t*>(section.view);
        three_checks(
            *vk, imported, args.seed, out,
            [&](std::uint64_t s) {
                fill_pattern(base, kRegion, s);
                fill_pattern(base + kAliasPage * kPage, kPage, ~s);              // brouille la page 5 par la vue linéaire
                fill_pattern(alias.address, kPage, s, kAliasPage * kPage);     // puis l'écrit par la seconde vue
            },
            [&](std::uint64_t s) {
                return check_pattern(base, kRegion, s).mismatches +
                       check_pattern(alias.address, kPage, s, kAliasPage * kPage).mismatches;
            });
    }
    vk->destroy(imported);
    return out.all_checks_ok() ? exit_pass : exit_fail;
}

// P-04b Import sans engagement (informatif) : comme P-04 sans MEM_COMMIT. PASS s'il ne plante pas ; la valeur dit si
// le pilote a accepté (« ok ») ou refusé (« refused ») ; un plantage de l'enfant donne « crash » côté parent.
int case_p04b(const ChildArgs&, VkContext* vk, CaseOutput& out) {
    if (!import_alignment_ok(*vk, out)) return exit_unsupported;
    Section section;
    if (!section.create(kRegion, false)) { out.note = "section de 64 Mio"; return exit_skipped_resource; }
    Buffer imported;
    const VkResult r = vk->import_host_buffer(section.view, kRegion, imported);
    out.values.field("import_uncommitted", r == VK_SUCCESS ? "ok" : "refused").field("import_result", vk_result_name(r));
    vk->destroy(imported);
    return exit_pass;
}

// P-11 Contamination après refus (drapeau POISON) : un import volontairement invalide (vue en lecture seule d'un
// fichier réel, puis un pointeur non aligné), puis une allocation device-local de 1 Mio sur le même VkInstance.
// PASS s'il ne plante pas ; poison = vrai si l'allocation de 1 Mio échoue.
int case_p11(const ChildArgs&, VkContext* vk, CaseOutput& out) {
    if (!vk->caps.external_memory_host) { out.note = "VK_EXT_external_memory_host absente"; return exit_unsupported; }
    wchar_t dir[MAX_PATH] = {}, path[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, dir) || !GetTempFileNameW(dir, L"rcp", 0, path)) return exit_setup_error;
    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (file == INVALID_HANDLE_VALUE) return exit_setup_error;
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(kPage), nullptr);
    void* readonly = mapping ? MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, kPage) : nullptr;
    Buffer b;
    const VkResult refused_file = readonly ? vk->import_host_buffer(readonly, kPage, b) : VK_ERROR_INITIALIZATION_FAILED;
    vk->destroy(b);
    void* host = VirtualAlloc(nullptr, 2 * kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    const VkResult refused_misaligned =
        host ? vk->import_host_buffer(static_cast<std::uint8_t*>(host) + 8, kPage, b) : VK_ERROR_INITIALIZATION_FAILED;
    vk->destroy(b);

    Buffer probe;
    const VkResult after = vk->create_buffer(1u << 20, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, probe);
    vk->destroy(probe);
    out.values.field("readonly_file_import", vk_result_name(refused_file))
        .field("misaligned_import", vk_result_name(refused_misaligned))
        .field("allocation_after", vk_result_name(after)).field("poison", after != VK_SUCCESS);
    if (host) VirtualFree(host, 0, MEM_RELEASE);
    if (readonly) UnmapViewOfFile(readonly);
    if (mapping) CloseHandle(mapping);
    CloseHandle(file);
    return exit_pass;
}

// P-05 Taille d'import (drapeau TRUNC32) : imports VirtualAlloc de 1 Gio, 3,75 Gio puis (avec --allow-large)
// 4 Gio + 64 Kio ; valeur témoin dans les 64 derniers Kio relue par copie GPU vers un buffer device-local.
// values : "trunc32" = témoin faux alors que l'import a rendu VK_SUCCESS.
int case_p05(const ChildArgs& args, VkContext* vk, CaseOutput& out) {
    if (!import_alignment_ok(*vk, out)) return exit_unsupported;

    constexpr std::uint64_t k1GiB = 1ull << 30;
    constexpr std::uint64_t k375GiB = 15ull << 28;         // 3,75 Gio (3840 Mio)
    constexpr std::uint64_t k4GiBPlus = (4ull << 30) + kPage;

    struct Step {
        const char* tag;
        std::uint64_t bytes;
        std::uint64_t seed_xor;
        bool check_trunc32;
    };
    const Step steps[] = {
        {"1g", k1GiB, 0x1001ull, false},
        {"375g", k375GiB, 0x2002ull, false},
        {"4g_plus", k4GiBPlus, 0x3003ull, true},
    };

    Buffer dev_tail;
    if (vk->create_buffer(kPage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, dev_tail) != VK_SUCCESS) {
        out.note = "buffer device-local de 64 Kio impossible";
        return exit_skipped_resource;
    }

    bool trunc32 = false;
    for (const Step& st : steps) {
        void* host = VirtualAlloc(nullptr, static_cast<SIZE_T>(st.bytes), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!host) {
            vk->destroy(dev_tail);
            out.note = std::string("RAM insuffisante pour VirtualAlloc (") + st.tag + ")";
            return exit_skipped_resource;
        }

        const std::uint64_t step_seed = args.seed ^ st.seed_xor;
        auto* base = static_cast<std::uint8_t*>(host);
        // Brouille les 64 premiers Kio avec un motif opposé pour détecter tout repliement 32 bits vers l'offset 0.
        fill_pattern(base, kPage, ~step_seed);
        fill_pattern(base + st.bytes - kPage, kPage, step_seed);

        Buffer imported;
        const VkResult ir = vk->import_host_buffer(host, st.bytes, imported);
        out.values.field(std::string("import_") + st.tag + "_result", vk_result_name(ir));

        std::uint64_t mismatches = 0;
        if (ir == VK_SUCCESS) {
            BdaCheck bda{};
            VkResult cr = vk->copy(imported.buffer, dev_tail.buffer, kPage, st.bytes - kPage, 0);
            if (cr == VK_SUCCESS) cr = vk->bda_read(dev_tail.address, kPage, step_seed, bda);
            mismatches = (cr == VK_SUCCESS) ? bda.mismatches : ~0ull;
            out.values.field(std::string("tail_") + st.tag + "_mismatches", mismatches);
            if (st.check_trunc32 && mismatches != 0) trunc32 = true;
        }

        vk->destroy(imported);
        VirtualFree(host, 0, MEM_RELEASE);
    }

    vk->destroy(dev_tail);
    out.values.field("trunc32", trunc32);
    return exit_pass;
}

// P-13 Budget d'allocations (drapeau ALLOC_BUDGET) : imports successifs de sections distinctes de 64 Kio jusqu'à
// l'échec ou 8192 ; values : "max_live_allocations".
int case_p13(const ChildArgs&, VkContext* vk, CaseOutput& out) {
    if (!import_alignment_ok(*vk, out)) return exit_unsupported;

    constexpr std::uint32_t kTarget = 8192;
    std::vector<std::unique_ptr<Section>> sections;
    std::vector<Buffer> buffers;
    sections.reserve(kTarget);
    buffers.reserve(kTarget);

    std::string stop_reason = "target_reached";
    std::string stop_result = "VK_SUCCESS";

    for (std::uint32_t i = 0; i < kTarget; ++i) {
        auto s = std::make_unique<Section>();
        if (!s->create(kPage, true)) {
            stop_reason = "section";
            break;
        }
        Buffer b;
        const VkResult r = vk->import_host_buffer(s->view, kPage, b);
        if (r != VK_SUCCESS) {
            stop_reason = "vulkan_import";
            stop_result = vk_result_name(r);
            vk->destroy(b);
            break;
        }
        sections.push_back(std::move(s));
        buffers.push_back(b);
    }

    const std::uint32_t live = static_cast<std::uint32_t>(buffers.size());
    // Libérer les buffers/mémoires Vulkan avant de démarrer le démontage des vues Windows.
    for (Buffer& b : buffers) vk->destroy(b);
    buffers.clear();
    sections.clear();

    out.values.field("target", kTarget).field("max_live_allocations", live)
        .field("stop_reason", stop_reason).field("stop_result", stop_result);
    return exit_pass;
}

// P-14 Volume importable total (mesure, manuelle) : imports de 1 Gio jusqu'à l'échec ou 75 % de la RAM physique
// (GlobalMemoryStatusEx) ; values : "max_import_total".
int case_p14(const ChildArgs&, VkContext* vk, CaseOutput& out) {
    if (!import_alignment_ok(*vk, out)) return exit_unsupported;

    constexpr std::uint64_t kChunk = 1ull << 30;   // 1 Gio
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms) || ms.ullTotalPhys < kChunk) {
        out.note = "RAM physique insuffisante ou illisible";
        return exit_skipped_resource;
    }

    const std::uint64_t target = ((ms.ullTotalPhys / 4) * 3 / kChunk) * kChunk;
    const std::uint64_t max_chunks = target / kChunk;
    if (max_chunks == 0) {
        out.note = "75 % de la RAM physique < 1 Gio";
        return exit_skipped_resource;
    }

    std::vector<std::unique_ptr<Section>> sections;
    std::vector<Buffer> buffers;
    sections.reserve(static_cast<std::size_t>(max_chunks));
    buffers.reserve(static_cast<std::size_t>(max_chunks));

    std::string stop_reason = "target_reached";
    std::string stop_result = "VK_SUCCESS";

    for (std::uint64_t i = 0; i < max_chunks; ++i) {
        auto s = std::make_unique<Section>();
        if (!s->create(kChunk, true)) {
            stop_reason = "section";
            break;
        }
        Buffer b;
        const VkResult r = vk->import_host_buffer(s->view, kChunk, b);
        if (r != VK_SUCCESS) {
            stop_reason = "vulkan_import";
            stop_result = vk_result_name(r);
            vk->destroy(b);
            break;
        }
        sections.push_back(std::move(s));
        buffers.push_back(b);
    }

    const std::uint64_t imported_chunks = static_cast<std::uint64_t>(buffers.size());
    const std::uint64_t total_bytes = imported_chunks * kChunk;
    // Libérer les buffers/mémoires Vulkan avant de démonter les vues Windows.
    for (Buffer& b : buffers) vk->destroy(b);
    buffers.clear();
    sections.clear();

    out.values.field("chunk_bytes", kChunk).field("total_phys_bytes", static_cast<std::uint64_t>(ms.ullTotalPhys))
        .field("target_bytes", target).field("imported_chunks", imported_chunks)
        .field("max_import_total", total_bytes).field("stop_reason", stop_reason)
        .field("stop_result", stop_result);
    return exit_pass;
}

}  // namespace recity::memprobe
