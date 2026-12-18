// decide_memory_plan : D-01..D-10 lus dans fixtures/, puis les trois propriétés du cahier de l'Étape 1 sur
// 10 000 rapports dérivés de D-01. Usage : memory_plan_test --fixtures <dossier>
#include <memprobe/memory_plan.h>
#include <memprobe/report_json.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>

using namespace recity::memprobe;

namespace {

int failures = 0;
#define CHECK(c)                                                                    \
    do {                                                                            \
        if (!(c)) {                                                                 \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c);                 \
            ++failures;                                                             \
        }                                                                           \
    } while (0)

// Les dix vecteurs du cahier. La liste est explicite : une fixture qui manque est un échec, pas un oubli.
constexpr const char* kFixtures[] = {
    "d01_all_pass_64g",   "d02_p09_fail",         "d03_no_sparse_2g",        "d04_amd_windows_2g",
    "d05_low4g_256m",     "d06_p09_unstable",     "d07_wine_overcommit0_1g", "d08_poison_trunc32",
    "d09_p09_crash",      "d10_setup_error",
};

std::string flags_text(std::uint32_t flags) {
    std::string s;
    for (std::uint32_t b = 1; b <= flag_review; b <<= 1)
        if (flags & b) s += std::string(s.empty() ? "" : ",") + std::string(flag_name(static_cast<Flag>(b)));
    return s.empty() ? "-" : s;
}

void check_fixture(const Fixture& f) {
    const MemoryPlan p = decide_memory_plan(f.report, f.required_window);
    const ExpectedPlan& e = f.expected;
    const bool ok = p.path == e.path && p.segmented == e.segmented && p.segment_bytes == e.segment_bytes &&
                    p.segment_stride == e.segment_stride && p.s_eff == e.s_eff && p.flags == e.flags;
    if (!ok) {
        ++failures;
        std::printf("FAIL %s : obtenu %s seg=%d %llu/%llu s_eff=%llu [%s], attendu %s seg=%d %llu/%llu s_eff=%llu [%s]\n",
                    f.name.c_str(), std::string(to_string(p.path)).c_str(), p.segmented,
                    (unsigned long long)p.segment_bytes, (unsigned long long)p.segment_stride,
                    (unsigned long long)p.s_eff, flags_text(p.flags).c_str(), std::string(to_string(e.path)).c_str(),
                    e.segmented, (unsigned long long)e.segment_bytes, (unsigned long long)e.segment_stride,
                    (unsigned long long)e.s_eff, flags_text(e.flags).c_str());
    }
}

void set(ProbeReport& r, CaseId id, Verdict v) {
    CaseResult& c = r.cases[static_cast<std::size_t>(id)];
    c.runs = {v, v, v};
    c.run_count = 3;
}

void check_helpers(const ProbeReport& d01) {
    CHECK(required_window(0) == 4 * kGiB);
    CHECK(required_window(3 * kGiB) == 4 * kGiB);
    CHECK(required_window(4 * kGiB) == 5 * kGiB);
    CHECK(required_window(4 * kGiB + 1) == 6 * kGiB);
    CHECK(required_window(0, 9) == 9 * kGiB);
    CHECK(required_window(UINT64_MAX) % kGiB == 0);
    CHECK(segment_bytes_for(3 * kGiB) == 2 * kGiB);
    CHECK(segment_bytes_for(1536 * kMiB) == kGiB);
    CHECK(segment_bytes_for(64 * kKiB) == 0);
    // TRUNC32 et IMG4G posés d'office sur un pilote NVIDIA Windows non testé, jamais sous Wine.
    ProbeReport r = d01;
    r.platform.vendor_id = kVendorNvidia;
    r.measures.trunc32.reset();
    r.measures.img4g.reset();
    CHECK(decide_memory_plan(r).flags == (flag_trunc32 | flag_img4g));
    r.platform.wine = true;
    r.platform.overcommit = 1;
    CHECK(decide_memory_plan(r).flags == 0);
}

void check_reader() {
    Fixture f;
    std::string error;
    CHECK(!read_fixture(R"({"schema":1,"case":"x","bogus":1})", f, error) && error.find("bogus") != std::string::npos);
    error.clear();
    CHECK(!read_fixture(R"({"schema":2})", f, error));
    error.clear();
    json::Value v;
    CHECK(!json::parse("18446744073709551616", v, error));          // 2^64 : hors de 64 bits
    error.clear();
    CHECK(json::parse("18446744073709551615", v, error) && v.integer && v.magnitude == UINT64_MAX);
    CHECK(!json::parse(R"({"a":1,"a":2})", v, error));              // clé en double
}

void check_properties(const ProbeReport& d01) {
    std::mt19937_64 rng(1234);
    const Verdict vs[] = {Verdict::pass, Verdict::pass, Verdict::pass, Verdict::fail, Verdict::unsupported,
                          Verdict::crash};
    const auto rank = [](MemoryPath m) { return m == MemoryPath::plan_a ? 1 : 0; };
    for (int it = 0; it < 10000; ++it) {
        ProbeReport r = d01;
        for (std::size_t i = 0; i < kCaseCount; ++i) set(r, static_cast<CaseId>(i), vs[rng() % 6]);
        r.limits.sparse_binding = rng() % 4 != 0;
        r.limits.external_memory_host = rng() % 4 != 0;
        r.measures.s_gpu = (rng() % 80) * kGiB;
        r.measures.s_cpu = (rng() % 80 + 1) * kGiB;
        r.measures.poison = rng() % 2 != 0;
        r.measures.trunc32 = rng() % 2 != 0;
        r.platform.wine = rng() % 2 != 0;
        r.platform.overcommit = static_cast<int>(rng() % 2);
        const MemoryPlan p = decide_memory_plan(r);
        // Monotonie : un cas qui passe de PASS à FAIL ne mène jamais au plan A depuis un repli.
        for (std::size_t i = 0; i < kCaseCount; ++i) {
            if (!passes(r, static_cast<CaseId>(i))) continue;
            ProbeReport q = r;
            set(q, static_cast<CaseId>(i), Verdict::fail);
            CHECK(rank(decide_memory_plan(q).path) <= rank(p.path));
        }
        // Indépendance : les drapeaux ne changent ni le chemin ni l'adressage.
        ProbeReport q = r;
        q.measures.poison = !*r.measures.poison;
        q.measures.trunc32 = !*r.measures.trunc32;
        q.measures.bind_p95_64_ms = 9.0;
        q.measures.max_live_allocations = 10;
        q.measures.img4g = true;
        const MemoryPlan pq = decide_memory_plan(q);
        CHECK(pq.path == p.path && pq.segmented == p.segmented && pq.segment_bytes == p.segment_bytes);
        // Recalcul : augmenter S_req ne peut qu'ajouter le repli (b).
        const MemoryPlan pr = decide_memory_plan(r, 64 * kGiB);
        CHECK(pr.path == p.path);
        CHECK(!p.segmented || pr.segmented);
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::filesystem::path dir;
    for (int i = 1; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--fixtures") == 0) dir = argv[i + 1];
    if (dir.empty()) {
        std::puts("usage : memory_plan_test --fixtures <dossier>");
        return 2;
    }

    Fixture d01;
    bool have_d01 = false;
    for (const char* name : kFixtures) {
        Fixture f;
        std::string error;
        if (!load_fixture(dir / (std::string(name) + ".json"), f, error)) {
            std::printf("FAIL %s\n", error.c_str());
            ++failures;
            continue;
        }
        check_fixture(f);
        if (!have_d01) {
            d01 = f;
            have_d01 = true;
        }
    }
    check_reader();
    if (have_d01 && d01.name == "D-01") {
        check_helpers(d01.report);
        check_properties(d01.report);
    } else {
        std::puts("FAIL D-01 illisible : propriétés non vérifiées");
        ++failures;
    }

    std::printf(failures ? "%d échec(s)\n" : "D-01..D-10 et propriétés : tout passe\n", failures);
    return failures != 0;
}
