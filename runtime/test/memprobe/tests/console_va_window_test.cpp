// ConsoleVaWindow : cas C-01..C-14 du cahier de tests de l'Étape 1. CPU seul, sans Windows ni Vulkan.
#include <memprobe/console_va_window.h>

#include <chrono>
#include <cstdio>
#include <map>
#include <random>
#include <utility>
#include <vector>

using namespace recity::memprobe;

namespace {

constexpr std::uint64_t P = kCvwPageBytes;
constexpr std::uint64_t MiB = std::uint64_t{1} << 20;
constexpr std::uint64_t GiB = std::uint64_t{1} << 30;

int failures = 0;
#define CHECK(c)                                                                    \
    do {                                                                            \
        if (!(c)) {                                                                 \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                 \
            ++failures;                                                             \
        }                                                                           \
    } while (0)
#define CHECK_R(expr, expected) CHECK((expr) == Result::expected)

// Tout l'état visible d'une petite fenêtre, page par page.
std::vector<Backing> snapshot(const ConsoleVaWindow& w) {
    std::vector<Backing> s;
    for (std::uint64_t va = 0; va < w.window_bytes(); va += P) s.push_back(w.resolve(va));
    return s;
}

// Applique des liaisons à une mémoire simulée : (cible, page dans la cible) -> stockage de la page.
using Sim = std::map<std::pair<std::uint32_t, std::uint64_t>, Backing>;
void apply_binds(Sim& sim, const std::vector<Bind>& binds) {
    for (const Bind& b : binds)
        for (std::uint64_t o = 0; o < b.bytes; o += P) {
            const Backing page = b.backing.id == kZeroBacking ? Backing{} : Backing{b.backing.id, b.backing.offset + o};
            if (page.id == kZeroBacking) sim.erase({b.target, (b.offset + o) / P});
            else sim[{b.target, (b.offset + o) / P}] = page;
        }
}
Backing sim_at(const Sim& sim, std::uint32_t target, std::uint64_t offset) {
    const auto it = sim.find({target, offset / P});
    return it == sim.end() ? Backing{} : it->second;
}

// C-01 : alignement.
void c01() {
    ConsoleVaWindow w(64 * MiB, 16);
    CHECK_R(w.register_backing(1, 16 * MiB), ok);
    CHECK_R(w.reserve(0, 32 * MiB, Kind::title), ok);
    CHECK_R(w.map(0, 4, {1, 0}), ok);
    (void)w.flush();
    const auto before = snapshot(w);
    CHECK_R(w.reserve(32 * MiB + 4096, P, Kind::title), misaligned);
    CHECK_R(w.reserve(32 * MiB, P + 1, Kind::title), misaligned);
    CHECK_R(w.reserve(32 * MiB, 0, Kind::title), misaligned);
    CHECK_R(w.map(4096, 1, {1, 0}), misaligned);
    CHECK_R(w.map(P, 1, {1, 4096}), misaligned);
    CHECK_R(w.map(P, 0, {1, 0}), misaligned);
    CHECK_R(w.unmap(4096, 1), misaligned);
    CHECK_R(w.register_backing(2, P + 1), misaligned);
    CHECK(snapshot(w) == before);
    CHECK(w.pending_pages() == 0);
}

// C-02 : bornes et débordement 64 bits.
void c02() {
    ConsoleVaWindow w(64 * MiB, 16);
    const auto before = snapshot(w);
    CHECK_R(w.reserve(60 * MiB, 8 * MiB, Kind::title), out_of_window);
    CHECK_R(w.reserve(UINT64_MAX - P + 1, P, Kind::title), out_of_window);
    CHECK_R(w.reserve(P, UINT64_MAX - P + 1, Kind::title), out_of_window);
    CHECK_R(w.map(UINT64_MAX - P + 1, 1, {1, 0}), out_of_window);
    CHECK_R(w.map(0, UINT64_MAX, {1, 0}), out_of_window);
    CHECK(snapshot(w) == before);
}

// C-03 : mappage simple et voisines.
void c03() {
    ConsoleVaWindow w(64 * MiB, 16);
    CHECK_R(w.register_backing(7, 16 * MiB), ok);
    CHECK_R(w.reserve(0, 64 * MiB, Kind::title), ok);
    CHECK_R(w.map(4 * MiB, 16, {7, 2 * MiB}), ok);
    for (std::uint64_t i = 0; i < 16; ++i) CHECK((w.resolve(4 * MiB + i * P) == Backing{7, 2 * MiB + i * P}));
    CHECK((w.resolve(4 * MiB + 3 * P + 100) == Backing{7, 2 * MiB + 3 * P + 100}));
    CHECK(w.resolve(4 * MiB - P) == Backing{});
    CHECK(w.resolve(4 * MiB + 16 * P) == Backing{});
}

// C-04 : remappage dans un lot -> une liaison par page, la dernière gagne.
void c04() {
    ConsoleVaWindow w(64 * MiB, 16);
    CHECK_R(w.register_backing(1, 16 * MiB), ok);
    CHECK_R(w.register_backing(2, 16 * MiB), ok);
    CHECK_R(w.reserve(0, 64 * MiB, Kind::title), ok);
    CHECK_R(w.map(0, 1, {1, 0}), ok);
    CHECK_R(w.map(0, 1, {2, 5 * P}), ok);
    CHECK((w.resolve(0) == Backing{2, 5 * P}));
    const auto binds = w.flush();
    CHECK(binds.size() == 1);
    CHECK((binds.size() == 1 && binds[0] == Bind{0, 0, P, {2, 5 * P}}));
    // Remis dans l'état du dernier flush : aucune liaison.
    CHECK_R(w.map(0, 1, {1, 0}), ok);
    CHECK_R(w.map(0, 1, {2, 5 * P}), ok);
    CHECK(w.flush().empty());
}

// C-05 : une page de stockage à deux VA.
void c05() {
    ConsoleVaWindow w(64 * MiB, 16);
    CHECK_R(w.register_backing(3, 16 * MiB), ok);
    CHECK_R(w.reserve(0, 64 * MiB, Kind::title), ok);
    CHECK_R(w.map(P, 1, {3, 8 * P}), ok);
    CHECK_R(w.map(40 * MiB, 1, {3, 8 * P}), ok);
    CHECK(w.resolve(P) == w.resolve(40 * MiB));
    const auto binds = w.flush();
    CHECK(binds.size() == 2);
    CHECK((binds.size() == 2 && binds[0].backing == Backing{3, 8 * P} && binds[1].backing == Backing{3, 8 * P}));
}

// C-06 : unmap partiel.
void c06() {
    ConsoleVaWindow w(64 * MiB, 16);
    CHECK_R(w.register_backing(1, 16 * MiB), ok);
    CHECK_R(w.reserve(0, 64 * MiB, Kind::title), ok);
    CHECK_R(w.map(0, 8, {1, 0}), ok);
    (void)w.flush();
    CHECK_R(w.unmap(2 * P, 3), ok);
    CHECK(w.resolve(2 * P) == Backing{} && w.resolve(4 * P) == Backing{});
    CHECK((w.resolve(P) == Backing{1, P} && w.resolve(5 * P) == Backing{1, 5 * P}));
    const auto binds = w.flush();
    CHECK((binds.size() == 1 && binds[0] == Bind{0, 2 * P, 3 * P, Backing{}}));
    CHECK_R(w.unregister_backing(1), backing_in_use);
}

// C-07 : fusion.
void c07() {
    ConsoleVaWindow w(64 * MiB, 16);
    CHECK_R(w.register_backing(1, 16 * MiB), ok);
    CHECK_R(w.reserve(0, 64 * MiB, Kind::title), ok);
    CHECK_R(w.map(0, 64, {1, 0}), ok);
    auto binds = w.flush();
    CHECK((binds.size() == 1 && binds[0] == Bind{0, 0, 4 * MiB, {1, 0}}));
    // Damier : 64 pages, stockage d'une page sur deux -> aucune fusion possible.
    for (std::uint64_t i = 0; i < 64; ++i) CHECK_R(w.map(8 * MiB + i * P, 1, {1, 2 * i * P}), ok);
    binds = w.flush();
    CHECK(binds.size() == 64);
}

// C-08 : 100 000 opérations aléatoires contre un modèle naïf, 5 graines, contigu puis segmenté.
// Après chaque flush : les pages touchées depuis le flush précédent (les seules que le modèle a pu changer) sont
// comparées au modèle par resolve() et par le simulateur, dans le segment k et le segment k - 1. Tous les 100 flushes
// et à la fin : toute la fenêtre, pour prendre une page que l'implémentation aurait changée à tort.
void c08_run(const WindowLayout& layout, std::uint64_t seed) {
    ConsoleVaWindow w(layout, 64);
    const std::uint64_t pages = layout.window_bytes / P;
    std::vector<Backing> model(pages);          // vérité attendue
    std::vector<bool> reserved(pages, false);
    std::map<std::uint64_t, std::uint64_t> resv; // début -> pages, miroir des réservations
    std::vector<std::uint64_t> touched;
    Sim sim;
    const std::uint32_t backings = 8;
    const std::uint64_t backing_pages = 256;
    for (std::uint32_t id = 1; id <= backings; ++id) CHECK_R(w.register_backing(id, backing_pages * P), ok);

    const auto page_ok = [&](std::uint64_t p) {
        const std::uint64_t va = p * P;
        const char* what = nullptr;
        const std::uint64_t k = w.segment_of(va);
        if (!(w.resolve(va) == model[p])) what = "resolve";
        else if (!(sim_at(sim, static_cast<std::uint32_t>(k), va - w.segment_base(k)) == model[p])) what = "segment k";
        else if (k >= 1 && !(sim_at(sim, static_cast<std::uint32_t>(k - 1), va - w.segment_base(k - 1)) == model[p]))
            what = "segment k - 1";
        if (!what) return true;
        std::printf("FAIL C-08 graine %llu, %s : page %llu\n", (unsigned long long)seed, what, (unsigned long long)p);
        ++failures;
        return false;
    };
    std::uint64_t flushes = 0;
    const auto flush_and_check = [&](bool full) {
        apply_binds(sim, w.flush());
        if (full) {
            for (std::uint64_t p = 0; p < pages; ++p)
                if (!page_ok(p)) return false;
        } else {
            for (std::uint64_t p : touched)
                if (!page_ok(p)) return false;
        }
        touched.clear();
        return true;
    };

    std::mt19937_64 rng(seed);
    for (int op = 0; op < 100000; ++op) {
        const std::uint64_t first = rng() % pages;
        const std::uint64_t n = 1 + rng() % 8;
        switch (rng() % 10) {
        case 0: case 1: {   // reserve
            const bool free = first + n <= pages && [&] {
                for (std::uint64_t i = first; i < first + n; ++i) if (reserved[i]) return false;
                return true;
            }();
            const auto same = resv.find(first);
            const bool replay = same != resv.end() && same->second == n;   // même réservation rejouée : ok
            const Result r = w.reserve(first * P, n * P, Kind::title);
            CHECK((free || replay) ? r == Result::ok : r != Result::ok);
            if (r == Result::ok) {
                for (std::uint64_t i = first; i < first + n; ++i) reserved[i] = true;
                resv[first] = n;
            }
            break;
        }
        case 2: case 3: case 4: case 5: {   // map
            const Backing b{static_cast<std::uint32_t>(1 + rng() % backings), (rng() % (backing_pages - 8)) * P};
            if (w.map(first * P, n, b) == Result::ok)
                for (std::uint64_t i = 0; i < n; ++i) {
                    model[first + i] = Backing{b.id, b.offset + i * P};
                    touched.push_back(first + i);
                }
            break;
        }
        case 6: case 7: {   // unmap
            if (w.unmap(first * P, n) == Result::ok)
                for (std::uint64_t i = 0; i < n; ++i) {
                    model[first + i] = Backing{};
                    touched.push_back(first + i);
                }
            break;
        }
        case 8: {   // release d'une réservation existante
            if (resv.empty()) break;
            auto it = resv.begin();
            std::advance(it, static_cast<long>(rng() % resv.size()));
            CHECK_R(w.release(it->first * P), ok);
            for (std::uint64_t i = it->first; i < it->first + it->second; ++i) {
                reserved[i] = false;
                model[i] = Backing{};
                touched.push_back(i);
            }
            resv.erase(it);
            break;
        }
        default:    // flush
            if (!flush_and_check(++flushes % 100 == 0)) return;
        }
    }
    (void)flush_and_check(true);
}

void c08() {
    for (const std::uint64_t seed : {std::uint64_t{1}, std::uint64_t{2}, std::uint64_t{3}, std::uint64_t{4}, std::uint64_t{5}}) {
        c08_run(WindowLayout{256 * MiB, 0}, seed);
        c08_run(WindowLayout{256 * MiB, 8 * MiB}, seed);   // segments de 8 Mio au pas de 4 Mio
    }
}

// C-09 : contrainte 4 Gio.
void c09() {
    ConsoleVaWindow w(8 * GiB, 16);
    CHECK_R(w.reserve(4 * GiB - 64 * MiB, 128 * MiB, Kind::descriptor_low4g), above_4g);
    CHECK_R(w.reserve(4 * GiB - 64 * MiB, 64 * MiB, Kind::descriptor_low4g), ok);
    CHECK_R(w.reserve(5 * GiB, 128 * MiB, Kind::layer), ok);
    CHECK_R(w.reserve(4 * GiB, 128 * MiB, Kind::layer), ok);
}

// C-10 : chevauchement et hors réservation ; même réservation rejouée = ok.
void c10() {
    ConsoleVaWindow w(64 * MiB, 16);
    CHECK_R(w.register_backing(1, 16 * MiB), ok);
    CHECK_R(w.reserve(4 * MiB, 4 * MiB, Kind::title), ok);
    CHECK_R(w.reserve(4 * MiB, 4 * MiB, Kind::title), ok);
    CHECK_R(w.reserve(4 * MiB, 4 * MiB, Kind::layer), overlap);
    CHECK_R(w.reserve(6 * MiB, 4 * MiB, Kind::title), overlap);
    CHECK_R(w.reserve(2 * MiB, 4 * MiB, Kind::title), overlap);
    CHECK_R(w.reserve(8 * MiB, 4 * MiB, Kind::title), ok);
    CHECK_R(w.map(20 * MiB, 1, {1, 0}), not_reserved);
    CHECK_R(w.map(8 * MiB - P, 2, {1, 0}), not_reserved);   // chevauche deux réservations
}

// C-11 : mode segmenté, segments de 2 Gio au pas de 1 Gio.
void c11() {
    ConsoleVaWindow w(WindowLayout{8 * GiB, 2 * GiB}, 16);
    CHECK(w.valid() && w.target_count() == 8 && w.segment_stride() == GiB);
    std::mt19937_64 rng(11);
    bool contained = true;
    for (int i = 0; i < 1000000; ++i) {
        const std::uint64_t va = rng() % (8 * GiB);
        const std::uint64_t len = 1 + rng() % (GiB - 1);   // < 1 Gio
        const std::uint64_t k = w.segment_of(va);
        contained = contained && k == (va >> 30) && va >= w.segment_base(k) &&
                    va + len <= w.segment_base(k) + w.segment_bytes();
    }
    CHECK(contained);
    CHECK_R(w.register_backing(1, 64 * MiB), ok);
    CHECK_R(w.reserve(0, 8 * GiB, Kind::title), ok);
    CHECK_R(w.map(GiB / 2, 1, {1, 0}), ok);            // premier Gio : 1 liaison
    auto binds = w.flush();
    CHECK((binds.size() == 1 && binds[0] == Bind{0, GiB / 2, P, {1, 0}}));
    CHECK_R(w.map(5 * GiB + P, 1, {1, P}), ok);        // ailleurs : 2 liaisons, segments 5 et 4
    binds = w.flush();
    CHECK((binds.size() == 2 && binds[0] == Bind{4, GiB + P, P, {1, P}} && binds[1] == Bind{5, P, P, {1, P}}));
    // Mises en page invalides.
    CHECK(!ConsoleVaWindow(WindowLayout{8 * GiB, 3 * GiB}, 16).valid());   // pas une puissance de 2
    CHECK(!ConsoleVaWindow(WindowLayout{8 * GiB, P}, 16).valid());         // pas < 64 Kio
    CHECK(!ConsoleVaWindow(WindowLayout{3 * GiB + P, 2 * GiB}, 16).valid());   // fenêtre non multiple du pas
    CHECK(ConsoleVaWindow(WindowLayout{0, 0}, 16).reserve(0, P, Kind::title) == Result::invalid_layout);
}

// C-12 : budget d'allocations.
void c12() {
    ConsoleVaWindow w(64 * MiB, 3);
    CHECK_R(w.register_backing(1, P), ok);
    CHECK_R(w.register_backing(2, P), ok);
    CHECK_R(w.register_backing(3, P), ok);
    CHECK_R(w.register_backing(4, P), allocation_budget);
    CHECK(w.backing_count() == 3);
    CHECK_R(w.register_backing(3, P), duplicate_backing);
    CHECK_R(w.register_backing(kZeroBacking, P), unknown_backing);
    CHECK_R(w.unregister_backing(3), ok);
    CHECK_R(w.register_backing(4, P), ok);
    CHECK_R(w.reserve(0, MiB, Kind::title), ok);
    CHECK_R(w.map(0, 2, {4, 0}), backing_range);       // 2 pages dans un stockage d'une page
    CHECK_R(w.map(0, 1, {9, 0}), unknown_backing);
}

// C-13 : libération.
void c13() {
    ConsoleVaWindow w(64 * MiB, 16);
    CHECK_R(w.register_backing(1, 16 * MiB), ok);
    CHECK_R(w.reserve(8 * MiB, 4 * MiB, Kind::title), ok);
    CHECK_R(w.map(8 * MiB, 4, {1, 0}), ok);
    (void)w.flush();
    CHECK_R(w.release(8 * MiB + P), not_reserved);     // pas le début de la réservation
    CHECK_R(w.release(8 * MiB), ok);
    const auto binds = w.flush();
    CHECK((binds.size() == 1 && binds[0] == Bind{0, 8 * MiB, 4 * P, Backing{}}));
    CHECK(w.resolve(8 * MiB) == Backing{});
    CHECK_R(w.map(8 * MiB, 1, {1, 0}), not_reserved);
    CHECK_R(w.unregister_backing(1), ok);
}

// C-14 : coût, informatif.
void c14() {
    ConsoleVaWindow w(4 * GiB, 16);
    CHECK_R(w.register_backing(1, 4 * GiB), ok);
    CHECK_R(w.reserve(0, 4 * GiB, Kind::title), ok);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint64_t i = 0; i < 65536; ++i) (void)w.map(i * P, 1, {1, (65535 - i) * P});
    const auto binds = w.flush();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(binds.size() == 65536);
    std::printf("C-14 : 65 536 changements + flush en %.1f ms%s\n", ms, ms > 50.0 ? " (ALERTE : > 50 ms)" : "");
}

}  // namespace

int main() {
    c01(); c02(); c03(); c04(); c05(); c06(); c07(); c08(); c09(); c10(); c11(); c12(); c13(); c14();
    std::printf(failures ? "%d échec(s)\n" : "C-01..C-14 : tout passe\n", failures);
    return failures != 0;
}
