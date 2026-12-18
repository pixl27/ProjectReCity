#!/usr/bin/env bash
# Lance vk_memory_probe.exe sous Wine (cahier de tests de l'Étape 1, plateformes Wine et llvmpipe).
#
#   run_memprobe_wine.sh <vk_memory_probe.exe> --out <rapport.json> [options de vk_memory_probe...]
#
# - Lit /proc/sys/vm/overcommit_memory et le transmet par RECITY_PROBE_OVERCOMMIT (0, 1 ou 2 ; vide si illisible),
#   que vk_memory_probe recopie dans platform.overcommit (drapeau WINE_OVERCOMMIT).
# - Convertit le chemin de --out en chemin Windows (winepath -w), pour que le rapport arrive au bon endroit.
# - Rend le code de sortie de vk_memory_probe : 0 décision, 1 BLOQUÉ, 2 usage, 3 rapport invalide, 4 écriture.
set -euo pipefail

if [ $# -lt 1 ]; then
    echo "usage : $0 <vk_memory_probe.exe> --out <rapport.json> [options...]" >&2
    exit 2
fi
exe=$1
shift

if [ ! -f "$exe" ]; then
    echo "run_memprobe_wine : exécutable introuvable : $exe" >&2
    exit 1
fi

overcommit=$(cat /proc/sys/vm/overcommit_memory 2>/dev/null || true)
case "$overcommit" in
    0|1|2) ;;
    *) overcommit="" ;;
esac
export RECITY_PROBE_OVERCOMMIT="$overcommit"
export WINEDEBUG="${WINEDEBUG:--all}"

args=()
while [ $# -gt 0 ]; do
    if [ "$1" = "--out" ] && [ $# -ge 2 ]; then
        out_dir=$(cd "$(dirname "$2")" && pwd)
        args+=("--out" "$(winepath -w "$out_dir/$(basename "$2")")")
        shift 2
    else
        args+=("$1")
        shift
    fi
done

echo "run_memprobe_wine : $(wine --version), noyau $(uname -r), vm.overcommit_memory=${overcommit:-?}" >&2
set +e
wine "$exe" "${args[@]}"
code=$?
set -e
exit "$code"
