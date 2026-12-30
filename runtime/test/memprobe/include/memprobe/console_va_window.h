#pragma once

// ConsoleVaWindow : table des VA console (pages de 64 Kio) -> stockage, et liaisons sparse à envoyer au GPU.
// Cahier de tests de l'Étape 1 (C-01..C-14) ; promue telle quelle vers runtime/src/ à l'Étape 2.
// Sans Windows ni Vulkan, bibliothèque standard seulement. Pas de verrou interne : l'appelant sérialise
// (à l'Étape 2, le verrou de l'adaptateur des hooks, pris après g_phys_mutex).
//
// Modèle :
//   - Une réservation est une plage [va, va + bytes) de la fenêtre. On ne mappe que dans une réservation.
//   - Un stockage (« backing ») est une allocation déclarée par register_backing (un import, une tranche de pool) :
//     elle compte dans le budget d'allocations. L'id 0 est la page zéro, jamais déclarée.
//   - map/unmap/release modifient la table tout de suite ; resolve() lit donc l'état après application des
//     liaisons en attente. flush() rend ces liaisons, fusionnées, et les oublie.
//   - Mode segmenté (repli (b)) : la fenêtre est couverte par des segments de segment_bytes qui commencent tous les
//     segment_bytes / 2. Une page est liée dans le segment va / pas et, sauf dans le premier pas, dans le précédent.

#include <algorithm>
#include <bit>
#include <cstdint>
#include <iterator>
#include <map>
#include <string_view>
#include <vector>

namespace recity::memprobe {

inline constexpr std::uint64_t kCvwPageBytes = 64 * 1024;
inline constexpr std::uint64_t kCvwLow4g = std::uint64_t{1} << 32;
inline constexpr std::uint32_t kZeroBacking = 0;

struct Backing {
    std::uint32_t id = kZeroBacking;     // 0 : page zéro
    std::uint64_t offset = 0;            // octets dans le stockage
    friend bool operator==(const Backing&, const Backing&) = default;
};

enum class Kind : std::uint8_t { title, layer, descriptor_low4g };

enum class Result : std::uint8_t {
    ok,
    misaligned,         // VA, taille ou offset non multiple de 64 Kio, ou taille nulle
    out_of_window,      // dépasse la fenêtre (débordement 64 bits compris)
    above_4g,           // Kind::descriptor_low4g qui finit au-delà de 4 Gio
    overlap,            // réservation qui en chevauche une autre
    not_reserved,       // plage hors d'une réservation unique, ou release d'une VA qui n'en commence pas une
    allocation_budget,  // register_backing au-delà du budget
    unknown_backing,    // id 0 ou id non déclaré
    duplicate_backing,  // id déjà déclaré
    backing_range,      // la plage de stockage dépasse sa taille
    backing_in_use,     // unregister_backing d'un stockage encore mappé
    invalid_layout,     // fenêtre ou segmentation invalide : aucune opération n'est faite
};

struct WindowLayout {
    std::uint64_t window_bytes = 0;      // contigu : taille de la CVW ; segmenté : va_limit (multiple du pas)
    std::uint64_t segment_bytes = 0;     // 0 : contigu ; sinon puissance de 2 >= 128 Kio, pas = segment_bytes / 2
};

// Une liaison sparse : `bytes` octets à l'offset `offset` du buffer cible `target` (0 en contigu, k = segment k),
// vers `backing`. Pour la page zéro (backing.id == 0), l'adaptateur Vulkan lie chaque page à la même page zéro
// (ou à VK_NULL_HANDLE si residencyNonResidentStrict) : backing.offset vaut 0 et n'a pas de sens.
struct Bind {
    std::uint32_t target = 0;
    std::uint64_t offset = 0;
    std::uint64_t bytes = 0;
    Backing backing;
    friend bool operator==(const Bind&, const Bind&) = default;
};

inline std::string_view to_string(Result r) noexcept {
    switch (r) {
    case Result::ok: return "ok";
    case Result::misaligned: return "misaligned";
    case Result::out_of_window: return "out_of_window";
    case Result::above_4g: return "above_4g";
    case Result::overlap: return "overlap";
    case Result::not_reserved: return "not_reserved";
    case Result::allocation_budget: return "allocation_budget";
    case Result::unknown_backing: return "unknown_backing";
    case Result::duplicate_backing: return "duplicate_backing";
    case Result::backing_range: return "backing_range";
    case Result::backing_in_use: return "backing_in_use";
    case Result::invalid_layout: return "invalid_layout";
    }
    return "";
}

class ConsoleVaWindow {
public:
    // Contigu (signature du cahier).
    ConsoleVaWindow(std::uint64_t window_bytes, std::uint32_t allocation_budget)
        : ConsoleVaWindow(WindowLayout{window_bytes, 0}, allocation_budget) {}

    ConsoleVaWindow(const WindowLayout& layout, std::uint32_t allocation_budget)
        : layout_(layout), budget_(allocation_budget) {
        const std::uint64_t w = layout.window_bytes;
        const std::uint64_t s = layout.segment_bytes;
        valid_ = w != 0 && w % kCvwPageBytes == 0;
        if (valid_ && s != 0) {
            stride_ = s / 2;
            valid_ = std::has_single_bit(s) && s >= 2 * kCvwPageBytes && w % stride_ == 0;
            targets_ = valid_ ? w / stride_ : 0;
        } else {
            stride_ = w;
            targets_ = valid_ ? 1 : 0;
        }
    }

    bool valid() const noexcept { return valid_; }
    bool segmented() const noexcept { return layout_.segment_bytes != 0; }
    std::uint64_t window_bytes() const noexcept { return layout_.window_bytes; }
    std::uint64_t segment_bytes() const noexcept { return segmented() ? layout_.segment_bytes : layout_.window_bytes; }
    std::uint64_t segment_stride() const noexcept { return stride_; }
    std::uint64_t target_count() const noexcept { return targets_; }
    // Segment choisi par le traducteur pour un accès qui commence à `va` (0 en contigu).
    std::uint64_t segment_of(std::uint64_t va) const noexcept { return segmented() ? va / stride_ : 0; }
    std::uint64_t segment_base(std::uint64_t k) const noexcept { return segmented() ? k * stride_ : 0; }
    std::size_t backing_count() const noexcept { return backings_.size(); }
    std::size_t pending_pages() const noexcept { return pending_.size(); }

    Result register_backing(std::uint32_t id, std::uint64_t bytes) {
        if (!valid_) return Result::invalid_layout;
        if (id == kZeroBacking) return Result::unknown_backing;
        if (bytes == 0 || bytes % kCvwPageBytes != 0) return Result::misaligned;
        if (backings_.count(id)) return Result::duplicate_backing;
        if (backings_.size() >= budget_) return Result::allocation_budget;
        backings_[id] = BackingInfo{bytes, 0};
        return Result::ok;
    }

    Result unregister_backing(std::uint32_t id) {
        if (!valid_) return Result::invalid_layout;
        const auto it = backings_.find(id);
        if (it == backings_.end()) return Result::unknown_backing;
        if (it->second.mapped_pages != 0) return Result::backing_in_use;
        backings_.erase(it);
        return Result::ok;
    }

    // Une même plage et un même genre déjà réservés : ok (idempotent, pour les hooks rejoués).
    Result reserve(std::uint64_t va, std::uint64_t bytes, Kind kind) {
        if (!valid_) return Result::invalid_layout;
        if (const Result r = check_range(va, bytes); r != Result::ok) return r;
        if (kind == Kind::descriptor_low4g && va + bytes > kCvwLow4g) return Result::above_4g;
        auto next = reservations_.lower_bound(va);
        if (next != reservations_.end() && next->first == va && next->second.bytes == bytes &&
            next->second.kind == kind)
            return Result::ok;
        if (next != reservations_.end() && next->first < va + bytes) return Result::overlap;
        if (next != reservations_.begin()) {
            const auto prev = std::prev(next);
            if (prev->first + prev->second.bytes > va) return Result::overlap;
        }
        reservations_[va] = Reservation{bytes, kind};
        return Result::ok;
    }

    // Tout ou rien : aucune page ne change si une vérification échoue.
    Result map(std::uint64_t va, std::uint64_t pages, Backing first) {
        if (!valid_) return Result::invalid_layout;
        if (pages == 0) return Result::misaligned;
        if (pages > layout_.window_bytes / kCvwPageBytes) return Result::out_of_window;
        const std::uint64_t bytes = pages * kCvwPageBytes;
        if (const Result r = check_range(va, bytes); r != Result::ok) return r;
        if (!covered(va, bytes)) return Result::not_reserved;
        if (first.id == kZeroBacking) return Result::unknown_backing;
        const auto b = backings_.find(first.id);
        if (b == backings_.end()) return Result::unknown_backing;
        if (first.offset % kCvwPageBytes != 0) return Result::misaligned;
        if (first.offset > b->second.bytes || bytes > b->second.bytes - first.offset) return Result::backing_range;
        for (std::uint64_t i = 0; i < pages; ++i)
            set_page(va / kCvwPageBytes + i, Backing{first.id, first.offset + i * kCvwPageBytes});
        return Result::ok;
    }

    Result unmap(std::uint64_t va, std::uint64_t pages) {
        if (!valid_) return Result::invalid_layout;
        if (pages == 0) return Result::misaligned;
        if (pages > layout_.window_bytes / kCvwPageBytes) return Result::out_of_window;
        const std::uint64_t bytes = pages * kCvwPageBytes;
        if (const Result r = check_range(va, bytes); r != Result::ok) return r;
        if (!covered(va, bytes)) return Result::not_reserved;
        unmap_range(va / kCvwPageBytes, pages);
        return Result::ok;
    }

    // `va` doit être le début d'une réservation. Ses pages repassent à la page zéro, puis elle disparaît.
    Result release(std::uint64_t va) {
        if (!valid_) return Result::invalid_layout;
        const auto it = reservations_.find(va);
        if (it == reservations_.end()) return Result::not_reserved;
        unmap_range(va / kCvwPageBytes, it->second.bytes / kCvwPageBytes);
        reservations_.erase(it);
        return Result::ok;
    }

    // Stockage de l'octet `va`, liaisons en attente comprises. Page zéro (ou hors fenêtre) : {0, 0}.
    Backing resolve(std::uint64_t va) const noexcept {
        if (!valid_ || va >= layout_.window_bytes) return {};
        const auto it = pages_.find(va / kCvwPageBytes);
        if (it == pages_.end()) return {};
        return Backing{it->second.id, it->second.offset + va % kCvwPageBytes};
    }

    // Liaisons depuis le dernier flush, triées par (cible, offset) et fusionnées. Une page remise dans l'état du
    // dernier flush n'en produit aucune.
    std::vector<Bind> flush() {
        std::vector<Bind> binds;
        if (!valid_) return binds;
        for (const auto& [page, before] : pending_) {
            const Backing now = current(page);
            if (now == before) continue;
            const std::uint64_t va = page * kCvwPageBytes;
            const Backing b = now.id == kZeroBacking ? Backing{} : now;
            if (!segmented()) {
                binds.push_back(Bind{0, va, kCvwPageBytes, b});
                continue;
            }
            const std::uint64_t k = va / stride_;
            if (k < targets_) binds.push_back(Bind{static_cast<std::uint32_t>(k), va - k * stride_, kCvwPageBytes, b});
            if (k >= 1 && k - 1 < targets_)
                binds.push_back(Bind{static_cast<std::uint32_t>(k - 1), va - (k - 1) * stride_, kCvwPageBytes, b});
        }
        pending_.clear();
        std::sort(binds.begin(), binds.end(), [](const Bind& a, const Bind& b) {
            return a.target != b.target ? a.target < b.target : a.offset < b.offset;
        });
        std::vector<Bind> merged;
        merged.reserve(binds.size());
        for (const Bind& b : binds) {
            if (!merged.empty()) {
                Bind& last = merged.back();
                const bool next_resource = last.target == b.target && last.offset + last.bytes == b.offset;
                const bool next_backing = last.backing.id == b.backing.id &&
                                          (b.backing.id == kZeroBacking ||
                                           last.backing.offset + last.bytes == b.backing.offset);
                if (next_resource && next_backing) {
                    last.bytes += b.bytes;
                    continue;
                }
            }
            merged.push_back(b);
        }
        return merged;
    }

private:
    struct Reservation {
        std::uint64_t bytes = 0;
        Kind kind = Kind::title;
    };
    struct BackingInfo {
        std::uint64_t bytes = 0;
        std::uint64_t mapped_pages = 0;
    };

    Result check_range(std::uint64_t va, std::uint64_t bytes) const noexcept {
        if (bytes == 0 || va % kCvwPageBytes != 0 || bytes % kCvwPageBytes != 0) return Result::misaligned;
        if (bytes > layout_.window_bytes || va > layout_.window_bytes - bytes) return Result::out_of_window;
        return Result::ok;
    }

    // Vrai si [va, va + bytes) tient dans une seule réservation.
    bool covered(std::uint64_t va, std::uint64_t bytes) const noexcept {
        auto it = reservations_.upper_bound(va);
        if (it == reservations_.begin()) return false;
        --it;
        return va - it->first < it->second.bytes && bytes <= it->second.bytes - (va - it->first);
    }

    Backing current(std::uint64_t page) const noexcept {
        const auto it = pages_.find(page);
        return it == pages_.end() ? Backing{} : it->second;
    }

    void set_page(std::uint64_t page, Backing b) {
        const Backing before = current(page);
        if (before == b) return;
        pending_.try_emplace(page, before);   // garde l'état du dernier flush
        if (before.id != kZeroBacking) {
            --backings_[before.id].mapped_pages;
            pages_.erase(page);
        }
        if (b.id != kZeroBacking) {
            ++backings_[b.id].mapped_pages;
            pages_[page] = b;
        }
    }

    void unmap_range(std::uint64_t first_page, std::uint64_t pages) {
        auto it = pages_.lower_bound(first_page);
        while (it != pages_.end() && it->first < first_page + pages) {
            const std::uint64_t page = it->first;
            ++it;   // set_page efface l'entrée courante
            set_page(page, Backing{});
        }
    }

    WindowLayout layout_;
    std::uint32_t budget_ = 0;
    bool valid_ = false;
    std::uint64_t stride_ = 0;
    std::uint64_t targets_ = 0;
    std::map<std::uint64_t, Reservation> reservations_;   // va de début -> réservation
    std::map<std::uint32_t, BackingInfo> backings_;
    std::map<std::uint64_t, Backing> pages_;              // pages mappées seulement (absente = page zéro)
    std::map<std::uint64_t, Backing> pending_;            // page modifiée -> son état au dernier flush
};

}  // namespace recity::memprobe
