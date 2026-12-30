#pragma once

// Lecture minimale des fixtures de decide_memory_plan (fixtures/dNN_*.json, schéma 1).
// Sans Windows ni Vulkan, bibliothèque standard seulement. Squelette : lecture seule ; l'écriture du rapport de
// vk_memory_probe s'ajoutera ici.
//
// Lecture stricte, pour qu'une faute de frappe dans une fixture échoue au lieu d'être ignorée :
//   - une clé inconnue ou en double est une erreur ;
//   - les tailles sont des entiers exacts sur 64 bits (pas de double), un dépassement est une erreur ;
//   - un champ optionnel de ProbeMeasures absent ou null donne std::nullopt.

#include "memory_plan.h"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace recity::memprobe {

// ---- Valeur JSON -------------------------------------------------------------------------------------------------

namespace json {

struct Value {
    enum class Kind : std::uint8_t { null, boolean, number, string, array, object };
    Kind kind = Kind::null;
    bool boolean = false;
    bool integer = false;             // nombre sans fraction ni exposant : `magnitude` est exact
    bool negative = false;
    std::uint64_t magnitude = 0;
    double real = 0;
    std::string string;
    std::vector<Value> array;
    // Objet : clés et valeurs dans l'ordre du fichier, en deux tableaux parallèles (un std::pair<std::string, Value>
    // exigerait Value complet ici ; std::vector<Value> est permis sur un type incomplet depuis C++17).
    std::vector<std::string> keys;
    std::vector<Value> values;

    const Value* find(std::string_view key) const noexcept {
        for (std::size_t i = 0; i < keys.size(); ++i)
            if (keys[i] == key) return &values[i];
        return nullptr;
    }
};

namespace detail {

class Parser {
public:
    explicit Parser(std::string_view text) : s_(text) {}

    bool parse(Value& out, std::string& error) {
        skip_space();
        if (!value(out, 0)) return fail_out(error);
        skip_space();
        if (pos_ != s_.size()) {
            set_error("contenu après la valeur");
            return fail_out(error);
        }
        return true;
    }

private:
    static constexpr int kMaxDepth = 64;

    bool fail_out(std::string& error) const {
        error = "JSON, octet " + std::to_string(error_pos_) + " : " + error_;
        return false;
    }
    bool set_error(const char* what) {
        if (error_.empty()) {
            error_ = what;
            error_pos_ = pos_;
        }
        return false;
    }
    bool at_end() const { return pos_ >= s_.size(); }
    char peek() const { return at_end() ? '\0' : s_[pos_]; }
    void skip_space() {
        while (!at_end() && (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r')) ++pos_;
    }
    bool literal(std::string_view word) {
        if (s_.substr(pos_, word.size()) != word) return set_error("littéral inconnu");
        pos_ += word.size();
        return true;
    }

    bool value(Value& out, int depth) {
        if (depth > kMaxDepth) return set_error("imbrication trop profonde");
        switch (peek()) {
        case '{': return object(out, depth);
        case '[': return array(out, depth);
        case '"': out.kind = Value::Kind::string; return string(out.string);
        case 't': out.kind = Value::Kind::boolean; out.boolean = true; return literal("true");
        case 'f': out.kind = Value::Kind::boolean; out.boolean = false; return literal("false");
        case 'n': out.kind = Value::Kind::null; return literal("null");
        default: return number(out);
        }
    }

    bool object(Value& out, int depth) {
        out.kind = Value::Kind::object;
        ++pos_;
        skip_space();
        if (peek() == '}') { ++pos_; return true; }
        for (;;) {
            skip_space();
            if (peek() != '"') return set_error("clé attendue");
            std::string key;
            if (!string(key)) return false;
            if (out.find(key)) return set_error("clé en double");
            skip_space();
            if (peek() != ':') return set_error("':' attendu");
            ++pos_;
            skip_space();
            Value v;
            if (!value(v, depth + 1)) return false;
            out.keys.push_back(std::move(key));
            out.values.push_back(std::move(v));
            skip_space();
            if (peek() == ',') { ++pos_; continue; }
            if (peek() == '}') { ++pos_; return true; }
            return set_error("',' ou '}' attendu");
        }
    }

    bool array(Value& out, int depth) {
        out.kind = Value::Kind::array;
        ++pos_;
        skip_space();
        if (peek() == ']') { ++pos_; return true; }
        for (;;) {
            skip_space();
            Value v;
            if (!value(v, depth + 1)) return false;
            out.array.push_back(std::move(v));
            skip_space();
            if (peek() == ',') { ++pos_; continue; }
            if (peek() == ']') { ++pos_; return true; }
            return set_error("',' ou ']' attendu");
        }
    }

    static void append_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out += static_cast<char>(cp);
        } else if (cp < 0x800) {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        } else {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    bool hex4(std::uint32_t& out) {
        if (s_.size() - pos_ < 4) return set_error("\\u incomplet");
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return set_error("chiffre hexadécimal attendu");
        }
        return true;
    }

    bool string(std::string& out) {
        ++pos_;   // '"'
        while (!at_end()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (static_cast<unsigned char>(c) < 0x20) return set_error("caractère de contrôle dans une chaîne");
            if (c != '\\') { out += c; continue; }
            if (at_end()) break;
            switch (s_[pos_++]) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                std::uint32_t cp = 0;
                if (!hex4(cp)) return false;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    std::uint32_t low = 0;
                    if (s_.substr(pos_, 2) != "\\u") return set_error("paire de substitution incomplète");
                    pos_ += 2;
                    if (!hex4(low) || low < 0xDC00 || low > 0xDFFF) return set_error("paire de substitution invalide");
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return set_error("substitution basse isolée");
                }
                append_utf8(out, cp);
                break;
            }
            default: return set_error("échappement inconnu");
            }
        }
        return set_error("chaîne non terminée");
    }

    bool number(Value& out) {
        const std::size_t start = pos_;
        out.kind = Value::Kind::number;
        out.negative = peek() == '-';
        if (out.negative) ++pos_;
        if (peek() < '0' || peek() > '9') return set_error("valeur attendue");
        if (peek() == '0' && pos_ + 1 < s_.size() && s_[pos_ + 1] >= '0' && s_[pos_ + 1] <= '9')
            return set_error("zéro initial");
        bool overflow = false;
        std::uint64_t m = 0;
        while (peek() >= '0' && peek() <= '9') {
            const auto d = static_cast<std::uint64_t>(s_[pos_++] - '0');
            if (m > (UINT64_MAX - d) / 10) overflow = true;
            else m = m * 10 + d;
        }
        bool fraction = false;
        if (peek() == '.') {
            fraction = true;
            ++pos_;
            if (peek() < '0' || peek() > '9') return set_error("chiffre attendu après '.'");
            while (peek() >= '0' && peek() <= '9') ++pos_;
        }
        if (peek() == 'e' || peek() == 'E') {
            fraction = true;
            ++pos_;
            if (peek() == '+' || peek() == '-') ++pos_;
            if (peek() < '0' || peek() > '9') return set_error("chiffre attendu dans l'exposant");
            while (peek() >= '0' && peek() <= '9') ++pos_;
        }
        out.integer = !fraction;
        if (out.integer && overflow) return set_error("entier hors de 64 bits");
        out.magnitude = out.integer ? m : 0;
        const std::string token(s_.substr(start, pos_ - start));
        out.real = std::strtod(token.c_str(), nullptr);
        return true;
    }

    std::string_view s_;
    std::size_t pos_ = 0;
    std::string error_;
    std::size_t error_pos_ = 0;
};

}  // namespace detail

inline bool parse(std::string_view text, Value& out, std::string& error) {
    out = Value{};
    return detail::Parser(text).parse(out, error);
}

}  // namespace json

// ---- Fixture -------------------------------------------------------------------------------------------------------

struct ExpectedPlan {
    MemoryPath path = MemoryPath::invalid_report;
    bool segmented = false;
    std::uint64_t segment_bytes = 0;
    std::uint64_t segment_stride = 0;
    std::uint64_t s_eff = 0;
    std::uint32_t flags = 0;
};

struct Fixture {
    std::string name;                                  // "D-01"
    ProbeReport report;
    std::uint64_t required_window = kDefaultRequiredWindow;
    ExpectedPlan expected;
};

namespace detail {

inline constexpr std::pair<std::string_view, CaseId> kCaseNames[] = {
    {"P-01", CaseId::p01}, {"P-02", CaseId::p02}, {"P-03", CaseId::p03}, {"P-04", CaseId::p04},
    {"P-04b", CaseId::p04b}, {"P-05", CaseId::p05}, {"P-06", CaseId::p06}, {"P-07", CaseId::p07},
    {"P-08", CaseId::p08}, {"P-09", CaseId::p09}, {"P-10", CaseId::p10}, {"P-11", CaseId::p11},
    {"P-12", CaseId::p12}, {"P-13", CaseId::p13}, {"P-14", CaseId::p14},
};

inline constexpr std::pair<std::string_view, Verdict> kVerdictNames[] = {
    {"PASS", Verdict::pass}, {"FAIL", Verdict::fail}, {"UNSUPPORTED", Verdict::unsupported},
    {"SETUP_ERROR", Verdict::setup_error}, {"SKIPPED_RESOURCE", Verdict::skipped_resource},
    {"CRASH", Verdict::crash}, {"UNSTABLE", Verdict::unstable},
};

inline constexpr std::pair<std::string_view, ImportUncommitted> kImportNames[] = {
    {"unknown", ImportUncommitted::unknown}, {"ok", ImportUncommitted::ok},
    {"refused", ImportUncommitted::refused}, {"crash", ImportUncommitted::crash},
};

// Lit un objet champ par champ ; la première erreur est gardée avec son chemin (« limits.max_buffer_size »).
class Reader {
public:
    explicit Reader(std::string& error) : error_(error) {}

    bool fail(std::string_view where, std::string_view what) {
        if (error_.empty()) error_ = std::string(where) + " : " + std::string(what);
        return false;
    }

    const json::Value* object(const json::Value& parent, std::string_view key, std::string_view where) {
        const json::Value* v = parent.find(key);
        if (!v || v->kind != json::Value::Kind::object) {
            fail(where, "objet attendu");
            return nullptr;
        }
        return v;
    }

    bool only_keys(const json::Value& obj, std::initializer_list<std::string_view> allowed, std::string_view where) {
        for (const std::string& k : obj.keys) {
            bool known = false;
            for (std::string_view a : allowed) known = known || a == k;
            if (!known) return fail(where, "clé inconnue « " + k + " »");
        }
        return true;
    }

    bool u64(const json::Value& obj, std::string_view key, std::uint64_t& out, std::string_view where) {
        const json::Value* v = obj.find(key);
        if (!v || v->kind != json::Value::Kind::number || !v->integer || (v->negative && v->magnitude != 0))
            return fail(where, "entier positif attendu pour « " + std::string(key) + " »");
        out = v->magnitude;
        return true;
    }

    bool u32(const json::Value& obj, std::string_view key, std::uint32_t& out, std::string_view where) {
        std::uint64_t wide = 0;
        if (!u64(obj, key, wide, where)) return false;
        if (wide > UINT32_MAX) return fail(where, "« " + std::string(key) + " » dépasse 32 bits");
        out = static_cast<std::uint32_t>(wide);
        return true;
    }

    bool i32(const json::Value& obj, std::string_view key, int& out, std::string_view where) {
        const json::Value* v = obj.find(key);
        if (!v || v->kind != json::Value::Kind::number || !v->integer || v->magnitude > 0x7FFFFFFF)
            return fail(where, "entier attendu pour « " + std::string(key) + " »");
        out = v->negative ? -static_cast<int>(v->magnitude) : static_cast<int>(v->magnitude);
        return true;
    }

    bool boolean(const json::Value& obj, std::string_view key, bool& out, std::string_view where) {
        const json::Value* v = obj.find(key);
        if (!v || v->kind != json::Value::Kind::boolean)
            return fail(where, "booléen attendu pour « " + std::string(key) + " »");
        out = v->boolean;
        return true;
    }

    // Absent ou null : rien. Sinon le type doit être le bon.
    static bool absent(const json::Value* v) { return !v || v->kind == json::Value::Kind::null; }

    bool opt_bool(const json::Value& obj, std::string_view key, std::optional<bool>& out, std::string_view where) {
        if (absent(obj.find(key))) { out.reset(); return true; }
        bool b = false;
        if (!boolean(obj, key, b, where)) return false;
        out = b;
        return true;
    }

    bool opt_u64(const json::Value& obj, std::string_view key, std::optional<std::uint64_t>& out,
                 std::string_view where) {
        if (absent(obj.find(key))) { out.reset(); return true; }
        std::uint64_t n = 0;
        if (!u64(obj, key, n, where)) return false;
        out = n;
        return true;
    }

    bool opt_u32(const json::Value& obj, std::string_view key, std::optional<std::uint32_t>& out,
                 std::string_view where) {
        if (absent(obj.find(key))) { out.reset(); return true; }
        std::uint32_t n = 0;
        if (!u32(obj, key, n, where)) return false;
        out = n;
        return true;
    }

    bool opt_double(const json::Value& obj, std::string_view key, std::optional<double>& out,
                    std::string_view where) {
        const json::Value* v = obj.find(key);
        if (absent(v)) { out.reset(); return true; }
        if (v->kind != json::Value::Kind::number) return fail(where, "nombre attendu pour « " + std::string(key) + " »");
        out = v->real;
        return true;
    }

    template <class T, std::size_t N>
    bool name(const json::Value* v, const std::pair<std::string_view, T> (&table)[N], T& out, std::string_view where) {
        if (!v || v->kind != json::Value::Kind::string) return fail(where, "chaîne attendue");
        for (const auto& [n, t] : table)
            if (n == v->string) { out = t; return true; }
        return fail(where, "nom inconnu « " + v->string + " »");
    }

private:
    std::string& error_;
};

inline bool read_platform(Reader& r, const json::Value& o, Platform& p) {
    constexpr std::string_view w = "platform";
    return r.only_keys(o, {"vendor_id", "device_id", "driver_version", "windows", "wine", "overcommit"}, w) &&
           r.u32(o, "vendor_id", p.vendor_id, w) && r.u32(o, "device_id", p.device_id, w) &&
           r.u32(o, "driver_version", p.driver_version, w) && r.boolean(o, "windows", p.windows, w) &&
           r.boolean(o, "wine", p.wine, w) && r.i32(o, "overcommit", p.overcommit, w);
}

inline bool read_limits(Reader& r, const json::Value& o, ProbeLimits& l) {
    constexpr std::string_view w = "limits";
    return r.only_keys(o, {"external_memory_host", "min_imported_host_pointer_alignment", "sparse_binding",
                           "sparse_residency_buffer", "sparse_residency_aliased", "residency_non_resident_strict",
                           "max_buffer_size", "sparse_address_space_size", "max_memory_allocation_size",
                           "max_memory_allocation_count"}, w) &&
           r.boolean(o, "external_memory_host", l.external_memory_host, w) &&
           r.u64(o, "min_imported_host_pointer_alignment", l.min_imported_host_pointer_alignment, w) &&
           r.boolean(o, "sparse_binding", l.sparse_binding, w) &&
           r.boolean(o, "sparse_residency_buffer", l.sparse_residency_buffer, w) &&
           r.boolean(o, "sparse_residency_aliased", l.sparse_residency_aliased, w) &&
           r.boolean(o, "residency_non_resident_strict", l.residency_non_resident_strict, w) &&
           r.u64(o, "max_buffer_size", l.max_buffer_size, w) &&
           r.u64(o, "sparse_address_space_size", l.sparse_address_space_size, w) &&
           r.u64(o, "max_memory_allocation_size", l.max_memory_allocation_size, w) &&
           r.u32(o, "max_memory_allocation_count", l.max_memory_allocation_count, w);
}

inline bool read_measures(Reader& r, const json::Value& o, ProbeMeasures& m) {
    constexpr std::string_view w = "measures";
    if (!r.only_keys(o, {"low4g_bytes", "s_cpu", "s_gpu", "import_uncommitted", "trunc32", "bind_p95_64_ms",
                         "poison", "img4g", "max_live_allocations", "max_import_total"}, w))
        return false;
    if (!r.u64(o, "low4g_bytes", m.low4g_bytes, w) || !r.u64(o, "s_cpu", m.s_cpu, w) ||
        !r.u64(o, "s_gpu", m.s_gpu, w))
        return false;
    const json::Value* imp = o.find("import_uncommitted");
    if (Reader::absent(imp)) m.import_uncommitted = ImportUncommitted::unknown;
    else if (!r.name(imp, kImportNames, m.import_uncommitted, "measures.import_uncommitted")) return false;
    return r.opt_bool(o, "trunc32", m.trunc32, w) && r.opt_double(o, "bind_p95_64_ms", m.bind_p95_64_ms, w) &&
           r.opt_bool(o, "poison", m.poison, w) && r.opt_bool(o, "img4g", m.img4g, w) &&
           r.opt_u32(o, "max_live_allocations", m.max_live_allocations, w) &&
           r.opt_u64(o, "max_import_total", m.max_import_total, w);
}

// Un cas absent reste non exécuté (run_count 0) ; 1 à 3 exécutions par cas.
inline bool read_cases(Reader& r, const json::Value& o, std::array<CaseResult, kCaseCount>& cases) {
    for (std::size_t k = 0; k < o.keys.size(); ++k) {
        const std::string& key = o.keys[k];
        const json::Value& runs = o.values[k];
        const std::string where = "cases." + key;
        CaseId id = CaseId::count;
        for (const auto& [n, c] : kCaseNames)
            if (n == key) id = c;
        if (id == CaseId::count) return r.fail(where, "cas inconnu");
        if (runs.kind != json::Value::Kind::array || runs.array.empty() || runs.array.size() > kMaxRuns)
            return r.fail(where, "tableau de 1 à 3 verdicts attendu");
        CaseResult& c = cases[static_cast<std::size_t>(id)];
        c.run_count = static_cast<std::uint8_t>(runs.array.size());
        for (std::size_t i = 0; i < runs.array.size(); ++i)
            if (!r.name(&runs.array[i], kVerdictNames, c.runs[i], where)) return false;
    }
    return true;
}

inline bool read_expected(Reader& r, const json::Value& o, ExpectedPlan& e) {
    constexpr std::string_view w = "expected";
    if (!r.only_keys(o, {"path", "segmented", "segment_bytes", "segment_stride", "s_eff", "flags"}, w)) return false;
    const json::Value* path = o.find("path");
    if (!path || path->kind != json::Value::Kind::string) return r.fail("expected.path", "chaîne attendue");
    bool found = false;
    for (MemoryPath p : {MemoryPath::invalid_report, MemoryPath::blocked, MemoryPath::plan_a, MemoryPath::a_sparse,
                         MemoryPath::a_nonsparse})
        if (to_string(p) == path->string) { e.path = p; found = true; }
    if (!found) return r.fail("expected.path", "chemin inconnu « " + path->string + " »");
    if (!r.boolean(o, "segmented", e.segmented, w) || !r.u64(o, "segment_bytes", e.segment_bytes, w) ||
        !r.u64(o, "segment_stride", e.segment_stride, w) || !r.u64(o, "s_eff", e.s_eff, w))
        return false;
    const json::Value* flags = o.find("flags");
    if (!flags || flags->kind != json::Value::Kind::array) return r.fail("expected.flags", "tableau attendu");
    e.flags = 0;
    for (const json::Value& f : flags->array) {
        if (f.kind != json::Value::Kind::string) return r.fail("expected.flags", "nom de drapeau attendu");
        std::uint32_t bit = 0;
        for (std::uint32_t b = 1; b <= flag_review; b <<= 1)
            if (flag_name(static_cast<Flag>(b)) == f.string) bit = b;
        if (bit == 0) return r.fail("expected.flags", "drapeau inconnu « " + f.string + " »");
        e.flags |= bit;
    }
    return true;
}

}  // namespace detail

// Lit la partie « rapport » d'un objet JSON : platform, limits, measures, cases.
inline bool read_report(const json::Value& root, ProbeReport& report, std::string& error) {
    detail::Reader r(error);
    report = ProbeReport{};
    const json::Value *p = nullptr, *l = nullptr, *m = nullptr, *c = nullptr;
    return (p = r.object(root, "platform", "platform")) && detail::read_platform(r, *p, report.platform) &&
           (l = r.object(root, "limits", "limits")) && detail::read_limits(r, *l, report.limits) &&
           (m = r.object(root, "measures", "measures")) && detail::read_measures(r, *m, report.measures) &&
           (c = r.object(root, "cases", "cases")) && detail::read_cases(r, *c, report.cases);
}

inline bool read_fixture(std::string_view text, Fixture& fixture, std::string& error) {
    json::Value root;
    if (!json::parse(text, root, error)) return false;
    detail::Reader r(error);
    if (root.kind != json::Value::Kind::object) return r.fail("racine", "objet attendu");
    if (!r.only_keys(root, {"schema", "case", "platform", "limits", "measures", "cases", "required_window",
                            "expected"}, "racine"))
        return false;
    std::uint64_t schema = 0;
    if (!r.u64(root, "schema", schema, "racine")) return false;
    if (schema != static_cast<std::uint64_t>(kSchemaVersion)) return r.fail("schema", "version non prise en charge");
    fixture = Fixture{};
    const json::Value* name = root.find("case");
    if (!name || name->kind != json::Value::Kind::string) return r.fail("case", "chaîne attendue");
    fixture.name = name->string;
    if (!read_report(root, fixture.report, error)) return false;
    if (root.find("required_window") && !r.u64(root, "required_window", fixture.required_window, "racine"))
        return false;
    const json::Value* expected = r.object(root, "expected", "expected");
    return expected && detail::read_expected(r, *expected, fixture.expected);
}

inline bool load_fixture(const std::filesystem::path& file, Fixture& fixture, std::string& error) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        error = file.string() + " : lecture impossible";
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (read_fixture(text, fixture, error)) return true;
    error = file.filename().string() + " : " + error;
    return false;
}

}  // namespace recity::memprobe
