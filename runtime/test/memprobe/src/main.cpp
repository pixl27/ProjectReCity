// vk_memory_probe : sondes de l'Étape 1 (cahier de tests), un cas par processus enfant.
//
// Parent :
//   vk_memory_probe --out <rapport.json> [--gpu N] [--runs 1..3] [--cases P-01,P-04,...]
//                   [--required-window <Gio>] [--allow-large]
//   Codes de sortie : 0 décision rendue (plan A ou repli (a)), 1 BLOQUÉ, 2 usage, 3 rapport invalide
//   (un SETUP_ERROR, par exemple un cas non implémenté), 4 rapport impossible à écrire.
// Enfant (lancé par le parent, jamais à la main) :
//   vk_memory_probe --child <cas> --gpu N --run R --seed S [--allow-large] [--window-limit <octets>]
//   Une ligne JSON sur stdout, puis le code 0..4 du cas (cases.h).

#include <windows.h>
#include <shellapi.h>

#include <memprobe/memory_plan.h>
#include <memprobe/report_json.h>

#include "cases.h"
#include "child_runner.h"
#include "json_writer.h"
#include "vk_context.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace recity::memprobe;

namespace {

// ---- Arguments ---------------------------------------------------------------------------------------------------

std::string narrow(const wchar_t* w) {
    std::string s;
    for (; *w; ++w) s += static_cast<char>(*w < 128 ? *w : '?');
    return s;
}

struct Options {
    bool child = false;
    std::string child_case;
    std::string out;
    std::uint32_t gpu = 0;
    std::uint32_t runs = 3;
    std::uint32_t run = 1;
    std::uint64_t seed = 0;
    std::uint64_t window_limit = 0;
    std::uint64_t required_window_gib = 4;
    bool allow_large = false;
    std::vector<std::string> cases;
};

bool parse_u64(const std::string& s, std::uint64_t& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    out = std::strtoull(s.c_str(), &end, 0);
    return end && *end == '\0';
}

bool parse_options(Options& o) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;
    std::vector<std::string> a;
    for (int i = 1; i < argc; ++i) a.push_back(narrow(argv[i]));
    LocalFree(argv);
    for (std::size_t i = 0; i < a.size(); ++i) {
        const std::string& k = a[i];
        const bool has_value = i + 1 < a.size();
        std::uint64_t n = 0;
        if (k == "--allow-large") { o.allow_large = true; continue; }
        if (!has_value) return false;
        const std::string& v = a[++i];
        if (k == "--child") { o.child = true; o.child_case = v; }
        else if (k == "--out") o.out = v;
        else if (k == "--gpu" && parse_u64(v, n)) o.gpu = static_cast<std::uint32_t>(n);
        else if (k == "--runs" && parse_u64(v, n) && n >= 1 && n <= kMaxRuns) o.runs = static_cast<std::uint32_t>(n);
        else if (k == "--run" && parse_u64(v, n)) o.run = static_cast<std::uint32_t>(n);
        else if (k == "--seed" && parse_u64(v, n)) o.seed = n;
        else if (k == "--window-limit" && parse_u64(v, n)) o.window_limit = n;
        else if (k == "--required-window" && parse_u64(v, n) && n >= 1) o.required_window_gib = n;
        else if (k == "--cases") {
            std::size_t start = 0;
            while (start <= v.size()) {
                const std::size_t comma = v.find(',', start);
                const std::string name = v.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
                if (!find_case(name)) return false;
                o.cases.push_back(name);
                if (comma == std::string::npos) break;
                start = comma + 1;
            }
        } else return false;
    }
    return o.child ? find_case(o.child_case) != nullptr : !o.out.empty();
}

std::string_view verdict_name(Verdict v) {
    switch (v) {
    case Verdict::pass: return "PASS";
    case Verdict::fail: return "FAIL";
    case Verdict::unsupported: return "UNSUPPORTED";
    case Verdict::setup_error: return "SETUP_ERROR";
    case Verdict::skipped_resource: return "SKIPPED_RESOURCE";
    case Verdict::crash: return "CRASH";
    case Verdict::unstable: return "UNSTABLE";
    }
    return "CRASH";
}

Verdict verdict_of_code(int code) {
    switch (code) {
    case exit_pass: return Verdict::pass;
    case exit_fail: return Verdict::fail;
    case exit_unsupported: return Verdict::unsupported;
    case exit_setup_error: return Verdict::setup_error;
    case exit_skipped_resource: return Verdict::skipped_resource;
    default: return Verdict::crash;
    }
}

// ---- Enfant ------------------------------------------------------------------------------------------------------

int child_main(const Options& o) {
    const CaseInfo& info = *find_case(o.child_case);
    ChildArgs args{o.gpu, o.run, o.seed, o.allow_large, o.window_limit};
    CaseOutput out;
    out.values.begin_object();
    int code = exit_setup_error;
    std::unique_ptr<VkContext> vk;
    if (info.large && !o.allow_large) {
        out.note = "cas lourd : --allow-large absent";
        code = exit_skipped_resource;
    } else {
        std::string error;
        if (info.needs_vulkan && !(vk = VkContext::create(o.gpu, error))) {
            out.note = "Vulkan : " + error;
            code = exit_setup_error;
        } else {
            code = info.fn(args, vk.get(), out);
        }
    }
    out.values.end_object();
    if (code == exit_pass && !out.all_checks_ok()) code = exit_fail;   // un PASS exige toutes les vérifications

    JsonWriter line;
    line.begin_object().field("case", info.name).field("run", o.run).field("verdict", verdict_name(verdict_of_code(code)));
    line.key("values").raw(out.values.str());
    line.key("checks").begin_array();
    for (const auto& [name, ok] : out.checks) line.begin_object().field("name", name).field("ok", ok).end_object();
    line.end_array().field("note", out.note).end_object();
    std::fputs((line.str() + "\n").c_str(), stdout);
    std::fflush(stdout);
    vk.reset();
    return code;
}

// ---- Parent ------------------------------------------------------------------------------------------------------

struct RunRecord {
    ChildResult child;
    Verdict verdict = Verdict::crash;
    json::Value line;         // la ligne JSON de l'enfant (objet), si elle est valide
    bool line_ok = false;
};

const json::Value* values_of(const RunRecord& r) {
    return r.line_ok ? r.line.find("values") : nullptr;
}

std::optional<std::uint64_t> get_u64(const json::Value* v, std::string_view key) {
    const json::Value* f = v ? v->find(key) : nullptr;
    if (!f || f->kind != json::Value::Kind::number || !f->integer || f->negative) return std::nullopt;
    return f->magnitude;
}
std::optional<bool> get_bool(const json::Value* v, std::string_view key) {
    const json::Value* f = v ? v->find(key) : nullptr;
    if (!f || f->kind != json::Value::Kind::boolean) return std::nullopt;
    return f->boolean;
}
std::optional<double> get_double(const json::Value* v, std::string_view key) {
    const json::Value* f = v ? v->find(key) : nullptr;
    if (!f || f->kind != json::Value::Kind::number) return std::nullopt;
    return f->real;
}
std::optional<std::string> get_string(const json::Value* v, std::string_view key) {
    const json::Value* f = v ? v->find(key) : nullptr;
    if (!f || f->kind != json::Value::Kind::string) return std::nullopt;
    return f->string;
}

std::wstring widen(std::string_view s) { return std::wstring(s.begin(), s.end()); }

RunRecord run_case(const std::wstring& exe, const CaseInfo& c, const Options& o, std::uint32_t run,
                   std::uint64_t window_limit) {
    std::wstring cmd = L"\"" + exe + L"\" --child " + widen(c.name) + L" --gpu " + std::to_wstring(o.gpu) +
                       L" --run " + std::to_wstring(run) + L" --seed " + std::to_wstring(0x5EED0000ull + run) +
                       L" --window-limit " + std::to_wstring(window_limit);
    if (o.allow_large) cmd += L" --allow-large";
    RunRecord r;
    r.child = run_child(cmd, c.timeout_s);
    r.verdict = verdict_from_exit(r.child);
    // La dernière ligne non vide de stdout doit être l'objet JSON du cas, avec le même verdict que le code.
    std::string last;
    std::size_t end = r.child.out.find_last_not_of("\r\n");
    if (end != std::string::npos) {
        const std::size_t start = r.child.out.find_last_of('\n', end);
        last = r.child.out.substr(start == std::string::npos ? 0 : start + 1, end + 1 - (start == std::string::npos ? 0 : start + 1));
    }
    std::string error;
    r.line_ok = json::parse(last, r.line, error) && r.line.kind == json::Value::Kind::object &&
                get_string(&r.line, "case") == std::string(c.name) &&
                get_string(&r.line, "verdict") == std::string(verdict_name(r.verdict));
    if (!r.line_ok && r.verdict != Verdict::crash) r.verdict = Verdict::crash;
    return r;
}

std::uint64_t min_known(std::uint64_t a, std::uint64_t b) { return a == 0 ? b : (b == 0 ? a : std::min(a, b)); }

void fill_from_runs(const CaseInfo& c, const std::vector<RunRecord>& runs, ProbeReport& rep) {
    std::vector<const json::Value*> ok;
    for (const RunRecord& r : runs)
        if (r.verdict == Verdict::pass && values_of(r)) ok.push_back(values_of(r));
    ProbeMeasures& m = rep.measures;
    const auto min_of = [&](std::string_view key) {
        std::optional<std::uint64_t> best;
        for (const json::Value* v : ok)
            if (const auto x = get_u64(v, key)) best = best ? std::min(*best, *x) : *x;
        return best;
    };
    const auto any_true = [&](std::string_view key) {
        std::optional<bool> any;
        for (const json::Value* v : ok)
            if (const auto x = get_bool(v, key)) any = any.value_or(false) || *x;
        return any;
    };
    switch (c.id) {
    case CaseId::p01:
        if (!ok.empty()) {
            const json::Value* v = ok.front();
            rep.platform.vendor_id = static_cast<std::uint32_t>(get_u64(v, "vendor_id").value_or(0));
            rep.platform.device_id = static_cast<std::uint32_t>(get_u64(v, "device_id").value_or(0));
            rep.platform.driver_version = static_cast<std::uint32_t>(get_u64(v, "driver_version").value_or(0));
            ProbeLimits& l = rep.limits;
            l.external_memory_host = get_bool(v, "external_memory_host").value_or(false);
            l.min_imported_host_pointer_alignment = get_u64(v, "min_imported_host_pointer_alignment").value_or(0);
            l.sparse_binding = get_bool(v, "sparse_binding").value_or(false);
            l.sparse_residency_buffer = get_bool(v, "sparse_residency_buffer").value_or(false);
            l.sparse_residency_aliased = get_bool(v, "sparse_residency_aliased").value_or(false);
            l.residency_non_resident_strict = get_bool(v, "residency_non_resident_strict").value_or(false);
            l.max_buffer_size = get_u64(v, "max_buffer_size").value_or(0);
            l.sparse_address_space_size = get_u64(v, "sparse_address_space_size").value_or(0);
            l.max_memory_allocation_size = get_u64(v, "max_memory_allocation_size").value_or(0);
            l.max_memory_allocation_count = static_cast<std::uint32_t>(get_u64(v, "max_memory_allocation_count").value_or(0));
        }
        break;
    case CaseId::p02:
        m.low4g_bytes = min_of("low4g_bytes").value_or(0);
        m.s_cpu = min_of("s_cpu").value_or(0);
        break;
    case CaseId::p04b: {
        const bool crashed = std::any_of(runs.begin(), runs.end(), [](const RunRecord& r) { return r.verdict == Verdict::crash; });
        const auto s = ok.empty() ? std::nullopt : get_string(ok.front(), "import_uncommitted");
        m.import_uncommitted = crashed ? ImportUncommitted::crash
                               : s == "ok" ? ImportUncommitted::ok
                               : s == "refused" ? ImportUncommitted::refused
                                                : ImportUncommitted::unknown;
        break;
    }
    case CaseId::p05: m.trunc32 = any_true("trunc32"); break;
    case CaseId::p06: m.s_gpu = min_of("s_gpu").value_or(0); break;
    case CaseId::p10: {
        std::vector<double> v;
        for (const json::Value* x : ok)
            if (const auto d = get_double(x, "bind_p95_64_ms")) v.push_back(*d);
        if (!v.empty()) {
            std::sort(v.begin(), v.end());
            m.bind_p95_64_ms = v[v.size() / 2];
        }
        break;
    }
    case CaseId::p11: m.poison = any_true("poison"); break;
    case CaseId::p12: m.img4g = any_true("img4g"); break;
    case CaseId::p13:
        if (const auto x = min_of("max_live_allocations")) m.max_live_allocations = static_cast<std::uint32_t>(*x);
        break;
    case CaseId::p14: m.max_import_total = min_of("max_import_total"); break;
    default: break;
    }
}

bool running_under_wine() {
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

int read_overcommit() {
    char buf[16] = {};
    const DWORD n = GetEnvironmentVariableA("RECITY_PROBE_OVERCOMMIT", buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return -1;
    char* end = nullptr;
    const long v = std::strtol(buf, &end, 10);
    return (end && *end == '\0' && v >= 0 && v <= 2) ? static_cast<int>(v) : -1;
}

void write_optional_u64(JsonWriter& w, std::string_view k, const std::optional<std::uint64_t>& v) {
    w.key(k);
    if (v) w.value(*v); else w.null();
}
void write_optional_bool(JsonWriter& w, std::string_view k, const std::optional<bool>& v) {
    w.key(k);
    if (v) w.value(*v); else w.null();
}

std::string write_report(const ProbeReport& rep, const std::vector<std::pair<const CaseInfo*, std::vector<RunRecord>>>& all,
                         const std::string& device_name, std::uint64_t s_req, const MemoryPlan& plan) {
    JsonWriter w;
    w.begin_object().field("schema", kSchemaVersion).field("generator", "vk_memory_probe");
    w.key("device").begin_object().field("name", device_name).end_object();
    const Platform& p = rep.platform;
    w.key("platform").begin_object().field("vendor_id", p.vendor_id).field("device_id", p.device_id)
        .field("driver_version", p.driver_version).field("windows", p.windows).field("wine", p.wine)
        .field("overcommit", p.overcommit).end_object();
    const ProbeLimits& l = rep.limits;
    w.key("limits").begin_object().field("external_memory_host", l.external_memory_host)
        .field("min_imported_host_pointer_alignment", l.min_imported_host_pointer_alignment)
        .field("sparse_binding", l.sparse_binding).field("sparse_residency_buffer", l.sparse_residency_buffer)
        .field("sparse_residency_aliased", l.sparse_residency_aliased)
        .field("residency_non_resident_strict", l.residency_non_resident_strict)
        .field("max_buffer_size", l.max_buffer_size).field("sparse_address_space_size", l.sparse_address_space_size)
        .field("max_memory_allocation_size", l.max_memory_allocation_size)
        .field("max_memory_allocation_count", l.max_memory_allocation_count).end_object();
    const ProbeMeasures& m = rep.measures;
    static constexpr const char* kImport[] = {"unknown", "ok", "refused", "crash"};
    w.key("measures").begin_object().field("low4g_bytes", m.low4g_bytes).field("s_cpu", m.s_cpu)
        .field("s_gpu", m.s_gpu).field("import_uncommitted", kImport[static_cast<int>(m.import_uncommitted)]);
    write_optional_bool(w, "trunc32", m.trunc32);
    w.key("bind_p95_64_ms");
    if (m.bind_p95_64_ms) w.value(*m.bind_p95_64_ms); else w.null();
    write_optional_bool(w, "poison", m.poison);
    write_optional_bool(w, "img4g", m.img4g);
    write_optional_u64(w, "max_live_allocations",
                       m.max_live_allocations ? std::optional<std::uint64_t>(*m.max_live_allocations) : std::nullopt);
    write_optional_u64(w, "max_import_total", m.max_import_total);
    w.end_object();

    // Format relu par report_json.h : un tableau de verdicts par cas exécuté.
    w.key("cases").begin_object();
    for (const auto& [info, runs] : all) {
        w.key(info->name).begin_array();
        for (const RunRecord& r : runs) w.value(verdict_name(r.verdict));
        w.end_array();
    }
    w.end_object();
    // Le détail brut de chaque exécution (hors du format relu).
    w.key("runs").begin_object();
    for (const auto& [info, runs] : all) {
        w.key(info->name).begin_array();
        for (std::size_t i = 0; i < runs.size(); ++i) {
            const RunRecord& r = runs[i];
            w.begin_object().field("run", i + 1).field("exit_code", r.child.exit_code)
                .field("timed_out", r.child.timed_out).field("elapsed_ms", r.child.elapsed_ms)
                .field("verdict", verdict_name(r.verdict)).field("stdout_json_ok", r.line_ok);
            w.key("line");
            if (r.line_ok) {
                // La ligne de l'enfant, recopiée telle quelle (déjà validée par json::parse dans run_case).
                const std::string& out = r.child.out;
                const std::size_t end = out.find_last_not_of("\r\n");
                const std::size_t start = out.find_last_of('\n', end);
                w.raw(out.substr(start == std::string::npos ? 0 : start + 1, end + 1 - (start == std::string::npos ? 0 : start + 1)));
            } else {
                w.null();
            }
            w.field("stderr", r.child.err).end_object();
        }
        w.end_array();
    }
    w.end_object();
    w.field("required_window", s_req);
    w.key("decision").begin_object().field("path", to_string(plan.path)).field("segmented", plan.segmented)
        .field("segment_bytes", plan.segment_bytes).field("segment_stride", plan.segment_stride)
        .field("s_gpu", plan.s_gpu).field("s_cpu", plan.s_cpu).field("s_eff", plan.s_eff).field("s_req", plan.s_req);
    w.key("flags").begin_array();
    for (std::uint32_t b = 1; b <= flag_review; b <<= 1)
        if (plan.flags & b) w.value(flag_name(static_cast<Flag>(b)));
    w.end_array().end_object().end_object();
    return w.str() + "\n";
}

int parent_main(const Options& o) {
    wchar_t exe[MAX_PATH * 2] = {};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH * 2)) return 2;
    ProbeReport rep;
    rep.platform.windows = true;
    rep.platform.wine = running_under_wine();
    rep.platform.overcommit = rep.platform.wine ? read_overcommit() : -1;
    std::uint64_t window_limit = 0;
    std::string device_name;
    std::vector<std::pair<const CaseInfo*, std::vector<RunRecord>>> all;

    for (const CaseInfo& c : kCases) {
        if (!o.cases.empty() && std::find(o.cases.begin(), o.cases.end(), c.name) == o.cases.end()) continue;
        std::vector<RunRecord> runs;
        for (std::uint32_t run = 1; run <= o.runs; ++run) runs.push_back(run_case(exe, c, o, run, window_limit));
        CaseResult& cr = rep.cases[static_cast<std::size_t>(c.id)];
        cr.run_count = static_cast<std::uint8_t>(runs.size());
        for (std::size_t i = 0; i < runs.size(); ++i) cr.runs[i] = runs[i].verdict;
        fill_from_runs(c, runs, rep);
        if (c.id == CaseId::p01) {
            window_limit = min_known(rep.limits.max_buffer_size, rep.limits.sparse_address_space_size);
            for (const RunRecord& r : runs)
                if (const auto n = get_string(values_of(r), "device_name")) { device_name = *n; break; }
        }
        std::printf("%-6s %s\n", std::string(c.name).c_str(), std::string(verdict_name(consolidate(cr))).c_str());
        all.emplace_back(&c, std::move(runs));
    }

    const std::uint64_t s_req = o.required_window_gib * kGiB;
    const MemoryPlan plan = decide_memory_plan(rep, s_req);
    const std::string text = write_report(rep, all, device_name, s_req, plan);
    std::ofstream f(o.out, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    f.close();
    if (!f) {
        std::fprintf(stderr, "rapport impossible à écrire : %s\n", o.out.c_str());
        return 4;
    }
    std::printf("décision : %s%s\n", std::string(to_string(plan.path)).c_str(), plan.segmented ? " + repli (b)" : "");
    switch (plan.path) {
    case MemoryPath::invalid_report: return 3;
    case MemoryPath::blocked: return 1;
    default: return 0;
    }
}

}  // namespace

int main() {
    // Pas de boîte de dialogue d'erreur : un enfant qui plante doit simplement sortir (hérité par les enfants).
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    Options o;
    if (!parse_options(o)) {
        std::fputs("usage : vk_memory_probe --out <rapport.json> [--gpu N] [--runs 1..3] [--cases P-01,...] "
                   "[--required-window <Gio>] [--allow-large]\n", stderr);
        return 2;
    }
    if (!o.child) return parent_main(o);
    try {
        return child_main(o);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "exception : %s\n", e.what());
        return 5;   // CRASH
    }
}
