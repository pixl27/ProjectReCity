#pragma once

// Lance un cas dans un processus enfant (CreateProcessW), capture stdout/stderr, applique le délai et traduit le
// code de sortie en Verdict. L'enfant est placé dans un Job Object fermé à la fin : un délai dépassé tue aussi ses
// éventuels descendants.

#include <memprobe/memory_plan.h>

#include <cstdint>
#include <string>

namespace recity::memprobe {

struct ChildResult {
    bool launched = false;        // CreateProcessW a réussi
    bool timed_out = false;
    std::uint32_t exit_code = 0;  // brut (0..4 attendus ; 0xC0000005 pour une violation d'accès…)
    std::string out;              // stdout complet (au plus 1 Mio)
    std::string err;              // stderr, tronqué à 4 Kio
    double elapsed_ms = 0;
};

// `command_line` complète, exécutable compris (CreateProcessW la modifie : elle est copiée).
ChildResult run_child(const std::wstring& command_line, unsigned timeout_s);

// 0..4 -> pass, fail, unsupported, setup_error, skipped_resource ; tout le reste, délai ou échec de lancement ->
// crash. Un code 0 sans ligne JSON valide est aussi un crash (le parent le vérifie, pas cette fonction).
Verdict verdict_from_exit(const ChildResult& r) noexcept;

}  // namespace recity::memprobe
