// Buffers sparse.
//   Écrits : P-06 (S_gpu), P-07 (porte SPR), P-08 (requête sparse + import, porte SPI 1/2),
//            P-09 (sparse + import de bout en bout, porte SPI 2/2), P-10 (latence de liaison, drapeau BIND_SLOW).
#include "cases.h"
#include "pattern.h"
#include "vk_context.h"
#include "win_memory.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <numeric>
#include <string>
#include <vector>

namespace recity::memprobe {

namespace {

constexpr std::uint64_t kPage = 64 * 1024;
constexpr std::uint64_t kSparseBufSize = 1ull << 30;   // 1 Gio
constexpr std::uint64_t kMaxSparseCap = 1ull << 40;    // 1 Tio (plafond de dichotomie P-06)
constexpr std::uint64_t kImportRegion = 64ull << 20;   // 64 Mio (P-09)
constexpr std::uint64_t kTimeoutNs = 20'000'000'000ull;

bool sparse_ready(const VkContext& vk, CaseOutput& out) {
    const Capabilities& c = vk.caps;
    if (!c.sparse_binding || !c.sparse_residency_buffer || !c.queue_sparse) {
        out.note = "sparseBinding, sparseResidencyBuffer ou file SPARSE_BINDING absente";
        return false;
    }
    return true;
}

struct SparseBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize size = 0;
    VkDeviceAddress address = 0;
    VkMemoryRequirements req{};
};

void destroy_sparse_buffer(VkContext& vk, SparseBuffer& sb) {
    if (sb.buffer) vk.vk.vkDestroyBuffer(vk.device, sb.buffer, nullptr);
    sb = SparseBuffer{};
}

VkResult create_sparse_buffer(VkContext& vk, VkDeviceSize size, bool aliased, bool external_host, SparseBuffer& out) {
    out = SparseBuffer{};
    VkBufferCreateFlags flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
    if (aliased && vk.caps.sparse_residency_aliased) flags |= VK_BUFFER_CREATE_SPARSE_ALIASED_BIT;

    VkExternalMemoryBufferCreateInfo ebci{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ebci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, external_host ? &ebci : nullptr};
    bci.flags = flags;
    bci.size = size;
    bci.usage = VkContext::kProbeUsage;

    const VkResult r = vk.vk.vkCreateBuffer(vk.device, &bci, nullptr, &out.buffer);
    if (r != VK_SUCCESS) return r;
    out.size = size;
    vk.vk.vkGetBufferMemoryRequirements(vk.device, out.buffer, &out.req);
    VkBufferDeviceAddressInfo dai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    dai.buffer = out.buffer;
    out.address = vk.vk.vkGetBufferDeviceAddress(vk.device, &dai);
    return VK_SUCCESS;
}

VkResult alloc_device_memory(VkContext& vk, VkDeviceSize size, std::uint32_t type_bits, VkMemoryPropertyFlags required,
                             VkDeviceMemory& out_mem) {
    out_mem = VK_NULL_HANDLE;
    auto type = vk.find_memory_type(type_bits, required);
    if (!type && required != 0) type = vk.find_memory_type(type_bits, 0);
    if (!type) return VK_ERROR_FEATURE_NOT_PRESENT;

    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &flags};
    mai.allocationSize = size;
    mai.memoryTypeIndex = *type;
    return vk.vk.vkAllocateMemory(vk.device, &mai, nullptr, &out_mem);
}

VkResult bind_sparse_sync(VkContext& vk, VkBuffer buffer, const std::vector<VkSparseMemoryBind>& binds) {
    if (binds.empty()) return VK_SUCCESS;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    VkResult r = vk.vk.vkCreateFence(vk.device, &fci, nullptr, &fence);
    if (r != VK_SUCCESS) return r;

    VkSparseBufferMemoryBindInfo bbi{};
    bbi.buffer = buffer;
    bbi.bindCount = static_cast<std::uint32_t>(binds.size());
    bbi.pBinds = binds.data();

    VkBindSparseInfo bsi{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
    bsi.bufferBindCount = 1;
    bsi.pBufferBinds = &bbi;

    r = vk.vk.vkQueueBindSparse(vk.queue, 1, &bsi, fence);
    if (r == VK_SUCCESS) r = vk.vk.vkWaitForFences(vk.device, 1, &fence, VK_TRUE, kTimeoutNs);
    vk.vk.vkDestroyFence(vk.device, fence, nullptr);
    return r;
}

std::uint64_t next_rng(std::uint64_t& state) noexcept {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return state;
}

// Tire `count` indices de pages distincts dans [0, total_pages) à partir de `seed`.
std::vector<std::uint64_t> pick_dispersed_pages(std::uint64_t total_pages, std::size_t count, std::uint64_t seed) {
    std::vector<std::uint64_t> pool(static_cast<std::size_t>(total_pages));
    std::iota(pool.begin(), pool.end(), 0ull);
    std::uint64_t state = seed ? seed : 0x9E3779B97F4A7C15ull;
    const std::size_t n = std::min(count, pool.size());
    for (std::size_t i = 0; i < n; ++i) {
        const std::size_t j = i + static_cast<std::size_t>(next_rng(state) % (pool.size() - i));
        std::swap(pool[i], pool[j]);
    }
    pool.resize(n);
    return pool;
}

std::uint64_t min_nonzero(std::uint64_t a, std::uint64_t b) noexcept {
    if (a == 0) return b;
    if (b == 0) return a;
    return std::min(a, b);
}

}  // namespace

// P-08 Requête sparse + import (porte SPI, première moitié) : vkGetPhysicalDeviceExternalBufferProperties avec les
// flags sparse du GPU et HOST_ALLOCATION, puis création d'un buffer de 1 Gio avec VkExternalMemoryBufferCreateInfo.
int case_p08(const ChildArgs&, VkContext* vk, CaseOutput& out) {
    const Capabilities& c = vk->caps;
    if (!c.external_memory_host || !c.sparse_binding || !c.sparse_residency_buffer) {
        out.note = "extension d'import ou sparseResidencyBuffer absente";
        return exit_unsupported;
    }
    VkBufferCreateFlags flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
    if (c.sparse_residency_aliased) flags |= VK_BUFFER_CREATE_SPARSE_ALIASED_BIT;
    VkPhysicalDeviceExternalBufferInfo info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
    info.flags = flags;
    info.usage = VkContext::kProbeUsage;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkExternalBufferProperties props{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vk->vk.vkGetPhysicalDeviceExternalBufferProperties(vk->physical, &info, &props);
    const VkExternalMemoryFeatureFlags features = props.externalMemoryProperties.externalMemoryFeatures;
    out.values.field("external_memory_features", static_cast<std::uint32_t>(features)).field("aliased", c.sparse_residency_aliased);
    const bool importable = (features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
    out.check("importable", importable);
    if (!importable) {
        out.note = "sparse + host import non supporté par le driver (IMPORTABLE_BIT absent)";
        return exit_unsupported;
    }

    VkExternalMemoryBufferCreateInfo ebci{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ebci.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ebci};
    bci.flags = flags;
    bci.size = kSparseBufSize;
    bci.usage = VkContext::kProbeUsage;
    VkBuffer buffer = VK_NULL_HANDLE;
    const VkResult r = vk->vk.vkCreateBuffer(vk->device, &bci, nullptr, &buffer);
    if (buffer) vk->vk.vkDestroyBuffer(vk->device, buffer, nullptr);
    out.values.field("create_result", vk_result_name(r));
    out.check("create_sparse_import_buffer", r == VK_SUCCESS);
    return out.all_checks_ok() ? exit_pass : exit_fail;
}

// P-06 Taille max d'un buffer sparse (mesure S_gpu) : vkCreateBuffer(SPARSE_BINDING | SPARSE_RESIDENCY) par dichotomie
// au pas de 64 Kio depuis min(maxBufferSize, sparseAddressSpaceSize) ; sur la taille retenue, une page device-local
// liée à l'offset 0 et une à la fin (vkQueueBindSparse), écrites et relues par BDA. values : "s_gpu".
int case_p06(const ChildArgs& args, VkContext* vk, CaseOutput& out) {
    if (!sparse_ready(*vk, out)) return exit_unsupported;

    std::uint64_t cap = min_nonzero(vk->caps.max_buffer_size, vk->caps.sparse_address_space_size);
    if (cap == 0 || cap > kMaxSparseCap) cap = kMaxSparseCap;

    const auto try_create = [&](std::uint64_t bytes) -> bool {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
        bci.size = bytes;
        bci.usage = VkContext::kProbeUsage;
        VkBuffer buf = VK_NULL_HANDLE;
        const VkResult r = vk->vk.vkCreateBuffer(vk->device, &bci, nullptr, &buf);
        if (buf) vk->vk.vkDestroyBuffer(vk->device, buf, nullptr);
        return r == VK_SUCCESS;
    };

    std::uint64_t lo = 0;
    std::uint64_t hi = cap / kPage;
    while (lo < hi) {
        const std::uint64_t mid = lo + (hi - lo + 1) / 2;
        if (try_create(mid * kPage)) lo = mid;
        else hi = mid - 1;
    }

    std::uint64_t s_gpu = lo * kPage;
    SparseBuffer sb;
    VkResult r = s_gpu > 0 ? create_sparse_buffer(*vk, s_gpu, false, false, sb) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkDeviceSize page = kPage;
    if (r == VK_SUCCESS) {
        page = std::max<VkDeviceSize>(kPage, sb.req.alignment);
        const std::uint64_t aligned = (s_gpu / page) * page;
        if (aligned != s_gpu) {
            destroy_sparse_buffer(*vk, sb);
            s_gpu = aligned;
            r = s_gpu >= 2 * page ? create_sparse_buffer(*vk, s_gpu, false, false, sb) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }

    out.values.field("cap_bytes", cap).field("page_bytes", page).field("s_gpu", s_gpu);
    out.check("create_sparse_buffer", r == VK_SUCCESS && s_gpu >= 2 * page);
    if (r != VK_SUCCESS || s_gpu < 2 * page) {
        destroy_sparse_buffer(*vk, sb);
        out.values.field("create_result", vk_result_name(r));
        return exit_fail;
    }

    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = alloc_device_memory(*vk, 2 * page, sb.req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, mem);
    if (r != VK_SUCCESS) {
        destroy_sparse_buffer(*vk, sb);
        out.values.field("alloc_result", vk_result_name(r));
        out.note = "allocation device-local de 2 pages impossible";
        return exit_skipped_resource;
    }

    const std::vector<VkSparseMemoryBind> binds = {
        {0, page, mem, 0, 0},
        {s_gpu - page, page, mem, page, 0},
    };
    const VkResult bind_r = bind_sparse_sync(*vk, sb.buffer, binds);
    out.values.field("bind_result", vk_result_name(bind_r));
    out.check("bind_head_tail", bind_r == VK_SUCCESS);

    BdaCheck head{}, tail{};
    VkResult r_head = VK_ERROR_UNKNOWN;
    VkResult r_tail = VK_ERROR_UNKNOWN;
    if (bind_r == VK_SUCCESS) {
        const std::uint64_t seed_tail = args.seed ^ 0x1111111111111111ull;
        r_head = vk->bda_write(sb.address, page, args.seed);
        if (r_head == VK_SUCCESS) r_head = vk->bda_read(sb.address, page, args.seed, head);
        r_tail = vk->bda_write(sb.address + s_gpu - page, page, seed_tail);
        if (r_tail == VK_SUCCESS) r_tail = vk->bda_read(sb.address + s_gpu - page, page, seed_tail, tail);
    }
    out.values.field("head_mismatches", head.mismatches).field("tail_mismatches", tail.mismatches);
    out.check("bda_head", r_head == VK_SUCCESS && head.mismatches == 0);
    out.check("bda_tail", r_tail == VK_SUCCESS && tail.mismatches == 0);

    vk->vk.vkFreeMemory(vk->device, mem, nullptr);
    destroy_sparse_buffer(*vk, sb);
    return out.all_checks_ok() ? exit_pass : exit_fail;
}

// P-07 Sparse device-local (porte SPR) : buffer sparse de 1 Gio, 256 pages device-local à des offsets dispersés
// (graine), une page zéro liée en alias sur 16 offsets, écriture et lecture BDA, déliaison puis reliaison de 64 pages
// ailleurs.
int case_p07(const ChildArgs& args, VkContext* vk, CaseOutput& out) {
    if (!sparse_ready(*vk, out)) return exit_unsupported;

    const bool aliased = vk->caps.sparse_residency_aliased;
    SparseBuffer sb;
    VkResult r = create_sparse_buffer(*vk, kSparseBufSize, aliased, false, sb);
    out.values.field("buffer_bytes", kSparseBufSize).field("aliased", aliased);
    out.check("create_sparse_buffer", r == VK_SUCCESS);
    if (r != VK_SUCCESS) {
        out.values.field("create_result", vk_result_name(r));
        return exit_fail;
    }

    const VkDeviceSize page = std::max<VkDeviceSize>(kPage, sb.req.alignment);
    const std::uint64_t total_pages = kSparseBufSize / page;
    constexpr std::size_t kDataPages = 256;
    const std::size_t zero_count = aliased ? 16 : 1;
    constexpr std::size_t kRemapPages = 64;
    out.values.field("page_bytes", page).field("data_pages", kDataPages)
        .field("zero_aliases", zero_count).field("remapped_pages", kRemapPages);

    if (total_pages < kDataPages + zero_count + kRemapPages) {
        destroy_sparse_buffer(*vk, sb);
        out.note = "granularité sparse trop grande pour 1 Gio";
        return exit_unsupported;
    }

    const std::vector<std::uint64_t> picks = pick_dispersed_pages(total_pages, kDataPages + zero_count + kRemapPages, args.seed);
    VkDeviceMemory mem_data = VK_NULL_HANDLE;
    VkDeviceMemory mem_zero = VK_NULL_HANDLE;
    Buffer staging;
    if (alloc_device_memory(*vk, kDataPages * page, sb.req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, mem_data) != VK_SUCCESS ||
        alloc_device_memory(*vk, page, sb.req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, mem_zero) != VK_SUCCESS ||
        vk->create_buffer(page, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, staging) != VK_SUCCESS) {
        vk->destroy(staging);
        if (mem_zero) vk->vk.vkFreeMemory(vk->device, mem_zero, nullptr);
        if (mem_data) vk->vk.vkFreeMemory(vk->device, mem_data, nullptr);
        destroy_sparse_buffer(*vk, sb);
        out.note = "mémoire device-local ou staging insuffisante";
        return exit_skipped_resource;
    }

    std::vector<VkSparseMemoryBind> init_binds;
    init_binds.reserve(kDataPages + zero_count);
    for (std::size_t i = 0; i < kDataPages; ++i)
        init_binds.push_back({picks[i] * page, page, mem_data, i * page, 0});
    for (std::size_t i = 0; i < zero_count; ++i)
        init_binds.push_back({picks[kDataPages + i] * page, page, mem_zero, 0, 0});

    r = bind_sparse_sync(*vk, sb.buffer, init_binds);
    out.check("bind_initial", r == VK_SUCCESS);

    std::uint64_t zero_bad = 0;
    std::uint64_t data_bad = 0;
    std::uint64_t remap_bad = 0;
    bool zero_ok = false;
    bool data_ok = false;
    bool rebind_ok = false;
    bool remap_ok = false;

    if (r == VK_SUCCESS) {
        // Remplit la page zéro via son premier alias, puis relit tous les alias.
        VkResult zr = vk->submit([&](VkCommandBuffer cmd) {
            vk->vk.vkCmdFillBuffer(cmd, sb.buffer, picks[kDataPages] * page, page, 0u);
        });
        if (zr == VK_SUCCESS) {
            zero_ok = true;
            const auto* words = static_cast<const std::uint64_t*>(staging.mapped);
            for (std::size_t i = 0; i < zero_count; ++i) {
                zr = vk->copy(sb.buffer, staging.buffer, page, picks[kDataPages + i] * page, 0);
                if (zr != VK_SUCCESS) { zero_ok = false; break; }
                for (std::uint64_t w = 0; w < page / 8; ++w)
                    if (words[w] != 0) ++zero_bad;
            }
            if (zero_bad != 0) zero_ok = false;
        }

        // Écriture puis lecture BDA des 256 pages de données.
        data_ok = true;
        for (std::size_t i = 0; i < kDataPages; ++i) {
            const VkDeviceAddress addr = sb.address + picks[i] * page;
            if (vk->bda_write(addr, page, args.seed + i) != VK_SUCCESS) { data_ok = false; break; }
        }
        if (data_ok) {
            for (std::size_t i = 0; i < kDataPages; ++i) {
                BdaCheck chk{};
                const VkDeviceAddress addr = sb.address + picks[i] * page;
                if (vk->bda_read(addr, page, args.seed + i, chk) != VK_SUCCESS) { data_ok = false; break; }
                data_bad += chk.mismatches;
            }
            if (data_bad != 0) data_ok = false;
        }

        // Déliaison de 64 pages puis reliaison à 64 nouvelles adresses.
        std::vector<VkSparseMemoryBind> unbinds;
        std::vector<VkSparseMemoryBind> rebinds;
        unbinds.reserve(kRemapPages);
        rebinds.reserve(kRemapPages);
        for (std::size_t i = 0; i < kRemapPages; ++i) {
            unbinds.push_back({picks[i] * page, page, VK_NULL_HANDLE, 0, 0});
            rebinds.push_back({picks[kDataPages + zero_count + i] * page, page, mem_data, i * page, 0});
        }
        const VkResult ur = bind_sparse_sync(*vk, sb.buffer, unbinds);
        const VkResult rr = ur == VK_SUCCESS ? bind_sparse_sync(*vk, sb.buffer, rebinds) : ur;
        rebind_ok = (rr == VK_SUCCESS);

        if (rebind_ok) {
            remap_ok = true;
            for (std::size_t i = 0; i < kRemapPages; ++i) {
                BdaCheck chk{};
                const VkDeviceAddress addr = sb.address + picks[kDataPages + zero_count + i] * page;
                if (vk->bda_read(addr, page, args.seed + i, chk) != VK_SUCCESS) { remap_ok = false; break; }
                remap_bad += chk.mismatches;
            }
            if (remap_bad != 0) remap_ok = false;
        }
    }

    out.values.field("zero_mismatches", zero_bad).field("write_read_mismatches", data_bad).field("remap_mismatches", remap_bad);
    out.check("zero_aliases_zero", zero_ok);
    out.check("data_write_read", data_ok);
    out.check("rebind_64", rebind_ok);
    out.check("remap_read", remap_ok);

    vk->destroy(staging);
    vk->vk.vkFreeMemory(vk->device, mem_zero, nullptr);
    vk->vk.vkFreeMemory(vk->device, mem_data, nullptr);
    destroy_sparse_buffer(*vk, sb);
    return out.all_checks_ok() ? exit_pass : exit_fail;
}

// P-09 Sparse + import de bout en bout (porte SPI, seconde moitié) : buffer de P-08 (1 Gio), section de 64 Mio importée
// comme en P-04, 64 pages liées à des VA dispersées ; CPU -> GPU par BDA, GPU -> CPU après la fence, remappage d'une
// page, une page à deux VA.
int case_p09(const ChildArgs& args, VkContext* vk, CaseOutput& out) {
    if (!sparse_ready(*vk, out)) return exit_unsupported;
    const Capabilities& c = vk->caps;
    if (!c.external_memory_host || !vk->vk.vkGetMemoryHostPointerPropertiesEXT) {
        out.note = "VK_EXT_external_memory_host absente";
        return exit_unsupported;
    }
    if (c.min_imported_host_pointer_alignment == 0 || c.min_imported_host_pointer_alignment > kPage) {
        out.note = "alignement d'import > 64 Kio : " + std::to_string(c.min_imported_host_pointer_alignment);
        return exit_unsupported;
    }

    VkBufferCreateFlags flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;
    if (c.sparse_residency_aliased) flags |= VK_BUFFER_CREATE_SPARSE_ALIASED_BIT;
    VkPhysicalDeviceExternalBufferInfo info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
    info.flags = flags;
    info.usage = VkContext::kProbeUsage;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkExternalBufferProperties props{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vk->vk.vkGetPhysicalDeviceExternalBufferProperties(vk->physical, &info, &props);
    const VkExternalMemoryFeatureFlags features = props.externalMemoryProperties.externalMemoryFeatures;
    out.values.field("external_memory_features", static_cast<std::uint32_t>(features)).field("aliased", c.sparse_residency_aliased);
    if ((features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) == 0) {
        out.note = "sparse + host import non supporté par le driver (IMPORTABLE_BIT absent)";
        return exit_unsupported;
    }

    SparseBuffer sb;
    VkResult r = create_sparse_buffer(*vk, kSparseBufSize, c.sparse_residency_aliased, true, sb);
    out.check("create_sparse_import_buffer", r == VK_SUCCESS);
    if (r != VK_SUCCESS) {
        out.values.field("create_result", vk_result_name(r));
        return exit_fail;
    }

    const VkDeviceSize page = std::max<VkDeviceSize>(kPage, sb.req.alignment);
    const std::uint64_t total_pages = kSparseBufSize / page;
    const std::size_t bind_count = static_cast<std::size_t>(std::min<std::uint64_t>(64, kImportRegion / page));
    out.values.field("page_bytes", page).field("bound_pages", bind_count);
    if (bind_count < 2 || total_pages < bind_count + 2) {
        destroy_sparse_buffer(*vk, sb);
        out.note = "granularité sparse incompatible avec 64 Mio";
        return exit_unsupported;
    }

    Section section;
    if (!section.create(kImportRegion, true)) {
        destroy_sparse_buffer(*vk, sb);
        out.note = "section de 64 Mio";
        return exit_skipped_resource;
    }

    VkMemoryHostPointerPropertiesEXT hpp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    r = vk->vk.vkGetMemoryHostPointerPropertiesEXT(vk->device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                   section.view, &hpp);
    VkDeviceMemory imported_mem = VK_NULL_HANDLE;
    if (r == VK_SUCCESS) {
        const auto type = vk->find_memory_type(hpp.memoryTypeBits & sb.req.memoryTypeBits, 0);
        if (!type) {
            r = VK_ERROR_INVALID_EXTERNAL_HANDLE;
        } else {
            VkMemoryAllocateFlagsInfo af{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
            af.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
            VkImportMemoryHostPointerInfoEXT imp{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, &af};
            imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            imp.pHostPointer = section.view;
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp};
            mai.allocationSize = kImportRegion;
            mai.memoryTypeIndex = *type;
            r = vk->vk.vkAllocateMemory(vk->device, &mai, nullptr, &imported_mem);
        }
    }
    out.values.field("import_result", vk_result_name(r));
    out.check("import_host_memory", r == VK_SUCCESS);
    if (r != VK_SUCCESS) {
        destroy_sparse_buffer(*vk, sb);
        return exit_fail;
    }

    const std::vector<std::uint64_t> picks = pick_dispersed_pages(total_pages, bind_count + 2, args.seed);
    std::vector<VkSparseMemoryBind> binds;
    binds.reserve(bind_count);
    for (std::size_t i = 0; i < bind_count; ++i)
        binds.push_back({picks[i] * page, page, imported_mem, i * page, 0});

    r = bind_sparse_sync(*vk, sb.buffer, binds);
    out.check("bind_64", r == VK_SUCCESS);

    std::uint64_t c2g_bad = 0;
    std::uint64_t g2c_bad = 0;
    std::uint64_t remap_bad = 0;
    std::uint64_t alias_bad = 0;
    bool c2g_ok = false;
    bool g2c_ok = false;
    bool remap_ok = false;
    bool alias_ok = !c.sparse_residency_aliased;

    if (r == VK_SUCCESS) {
        auto* base = static_cast<std::uint8_t*>(section.view);

        // 1. CPU -> GPU par BDA
        c2g_ok = true;
        for (std::size_t i = 0; i < bind_count; ++i)
            fill_pattern(base + i * page, page, args.seed + i);
        for (std::size_t i = 0; i < bind_count; ++i) {
            BdaCheck chk{};
            if (vk->bda_read(sb.address + picks[i] * page, page, args.seed + i, chk) != VK_SUCCESS) { c2g_ok = false; break; }
            c2g_bad += chk.mismatches;
        }
        if (c2g_bad != 0) c2g_ok = false;

        // 2. GPU -> CPU après la fence
        const std::uint64_t seed2 = args.seed ^ 0xA5A5A5A5A5A5A5A5ull;
        g2c_ok = true;
        for (std::size_t i = 0; i < bind_count; ++i) {
            if (vk->bda_write(sb.address + picks[i] * page, page, seed2 + i) != VK_SUCCESS) { g2c_ok = false; break; }
        }
        if (g2c_ok) {
            for (std::size_t i = 0; i < bind_count; ++i)
                g2c_bad += check_pattern(base + i * page, page, seed2 + i).mismatches;
            if (g2c_bad != 0) g2c_ok = false;
        }

        // 3. Remappage d'une page (page 0 déplacée vers picks[bind_count])
        const std::vector<VkSparseMemoryBind> unbind0 = {{picks[0] * page, page, VK_NULL_HANDLE, 0, 0}};
        const std::vector<VkSparseMemoryBind> rebind0 = {{picks[bind_count] * page, page, imported_mem, 0, 0}};
        if (bind_sparse_sync(*vk, sb.buffer, unbind0) == VK_SUCCESS &&
            bind_sparse_sync(*vk, sb.buffer, rebind0) == VK_SUCCESS) {
            BdaCheck chk{};
            if (vk->bda_read(sb.address + picks[bind_count] * page, page, seed2, chk) == VK_SUCCESS) {
                remap_bad = chk.mismatches;
                remap_ok = (remap_bad == 0);
            }
        }

        // 4. Une page à deux VA (page 1 aliasée sur picks[1] et picks[bind_count + 1])
        if (c.sparse_residency_aliased) {
            const std::uint64_t seed3 = args.seed ^ 0x5A5A5A5A5A5A5A5Aull;
            const std::vector<VkSparseMemoryBind> alias1 = {{picks[bind_count + 1] * page, page, imported_mem, page, 0}};
            if (bind_sparse_sync(*vk, sb.buffer, alias1) == VK_SUCCESS &&
                vk->bda_write(sb.address + picks[1] * page, page, seed3) == VK_SUCCESS) {
                BdaCheck chk{};
                if (vk->bda_read(sb.address + picks[bind_count + 1] * page, page, seed3, chk) == VK_SUCCESS) {
                    alias_bad = chk.mismatches + check_pattern(base + page, page, seed3).mismatches;
                    alias_ok = (alias_bad == 0);
                }
            }
        }
    }

    out.values.field("cpu_to_gpu_mismatches", c2g_bad).field("gpu_to_cpu_mismatches", g2c_bad)
        .field("remap_mismatches", remap_bad).field("alias_mismatches", alias_bad);
    out.check("cpu_to_gpu_bda", c2g_ok);
    out.check("gpu_to_cpu_bda", g2c_ok);
    out.check("remap_page", remap_ok);
    if (c.sparse_residency_aliased) out.check("two_va_alias", alias_ok);

    vk->vk.vkFreeMemory(vk->device, imported_mem, nullptr);
    destroy_sparse_buffer(*vk, sb);
    return out.all_checks_ok() ? exit_pass : exit_fail;
}

// P-10 Latence de liaison (drapeau BIND_SLOW) : lots de 1, 64 et 1024 liaisons, 200 répétitions, temps de
// vkQueueBindSparse au signal du sémaphore timeline. values : p50/p95 par lot, "bind_p95_64_ms".
int case_p10(const ChildArgs&, VkContext* vk, CaseOutput& out) {
    if (!sparse_ready(*vk, out)) return exit_unsupported;
    if (!vk->caps.timeline_semaphore) {
        out.note = "timelineSemaphore absent";
        return exit_unsupported;
    }

    SparseBuffer sb;
    VkResult r = create_sparse_buffer(*vk, kSparseBufSize, false, false, sb);
    out.check("create_sparse_buffer", r == VK_SUCCESS);
    if (r != VK_SUCCESS) {
        out.values.field("create_result", vk_result_name(r));
        return exit_fail;
    }

    const VkDeviceSize page = std::max<VkDeviceSize>(kPage, sb.req.alignment);
    constexpr std::uint32_t kMaxBatch = 1024;
    constexpr std::uint32_t kReps = 200;
    constexpr std::uint32_t kWarmup = 5;
    if (kSparseBufSize / page < kMaxBatch) {
        destroy_sparse_buffer(*vk, sb);
        out.note = "granularité sparse trop grande pour 1024 liaisons";
        return exit_unsupported;
    }

    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = alloc_device_memory(*vk, kMaxBatch * page, sb.req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, mem);
    if (r != VK_SUCCESS) {
        destroy_sparse_buffer(*vk, sb);
        out.note = "allocation device-local pour P-10 impossible";
        return exit_skipped_resource;
    }

    VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    stci.initialValue = 0;
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci};
    VkSemaphore sem = VK_NULL_HANDLE;
    r = vk->vk.vkCreateSemaphore(vk->device, &sci, nullptr, &sem);
    out.check("create_timeline_semaphore", r == VK_SUCCESS);
    if (r != VK_SUCCESS) {
        vk->vk.vkFreeMemory(vk->device, mem, nullptr);
        destroy_sparse_buffer(*vk, sb);
        return exit_fail;
    }

    out.values.field("repetitions", kReps).field("page_bytes", page);
    std::uint64_t timeline_val = 0;

    const auto measure_batch = [&](std::uint32_t batch, const char* tag) {
        std::vector<VkSparseMemoryBind> bind_on(batch);
        std::vector<VkSparseMemoryBind> bind_off(batch);
        for (std::uint32_t i = 0; i < batch; ++i) {
            bind_on[i] = {i * page, page, mem, i * page, 0};
            bind_off[i] = {i * page, page, VK_NULL_HANDLE, 0, 0};
        }

        std::vector<double> samples;
        samples.reserve(kReps);
        bool ok = true;

        for (std::uint32_t iter = 0; iter < kWarmup + kReps; ++iter) {
            const auto& binds = (iter % 2 == 0) ? bind_on : bind_off;
            ++timeline_val;

            VkSparseBufferMemoryBindInfo bbi{};
            bbi.buffer = sb.buffer;
            bbi.bindCount = batch;
            bbi.pBinds = binds.data();

            VkTimelineSemaphoreSubmitInfo tssi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
            tssi.signalSemaphoreValueCount = 1;
            tssi.pSignalSemaphoreValues = &timeline_val;

            VkBindSparseInfo bsi{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO, &tssi};
            bsi.bufferBindCount = 1;
            bsi.pBufferBinds = &bbi;
            bsi.signalSemaphoreCount = 1;
            bsi.pSignalSemaphores = &sem;

            VkSemaphoreWaitInfo swi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            swi.semaphoreCount = 1;
            swi.pSemaphores = &sem;
            swi.pValues = &timeline_val;

            const auto t0 = std::chrono::steady_clock::now();
            VkResult br = vk->vk.vkQueueBindSparse(vk->queue, 1, &bsi, VK_NULL_HANDLE);
            if (br == VK_SUCCESS) br = vk->vk.vkWaitSemaphores(vk->device, &swi, kTimeoutNs);
            const auto t1 = std::chrono::steady_clock::now();
            if (br != VK_SUCCESS) { ok = false; break; }

            if (iter >= kWarmup) {
                samples.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
            }
        }

        out.check(std::string("bind_") + tag, ok && samples.size() == kReps);
        if (ok && samples.size() == kReps) {
            std::sort(samples.begin(), samples.end());
            const double p50 = samples[samples.size() / 2];
            const std::size_t idx95 = std::min(samples.size() - 1, (samples.size() * 95) / 100);
            const double p95 = samples[idx95];
            out.values.field(std::string("bind_p50_") + tag + "_ms", p50)
                .field(std::string("bind_p95_") + tag + "_ms", p95);
        }
    };

    measure_batch(1, "1");
    measure_batch(64, "64");
    measure_batch(1024, "1024");

    vk->vk.vkDestroySemaphore(vk->device, sem, nullptr);
    vk->vk.vkFreeMemory(vk->device, mem, nullptr);
    destroy_sparse_buffer(*vk, sb);
    return out.all_checks_ok() ? exit_pass : exit_fail;
}

}  // namespace recity::memprobe
