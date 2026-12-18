"""Empreinte graphique F d'une trace retail, et la taille de fenêtre S_req qui en découle.

Lit la trace de `gta6rt --run --trace FILE` (une ligne JSON par événement) et écrit trace_footprint.json, schéma 1
(fiche de conception de l'Étape 2, section 3) :

    F     = graphic_peak + layer_arena_peak_end
    S_req = max(4 Gio, ceil_Gio(1,25 * F), fixed_max_end_gib Gio)
    complete = presents >= 600

Le rapport ne contient que des tailles, des compteurs et des empreintes SHA-256 : aucune adresse et aucun octet de
l'exécutable. Les champs d'un événement autres que ceux listés ci-dessous sont ignorés, jamais recopiés.

Événements lus :
    xmem_footprint  graphic_peak, phys_peak, fixed_max_end_gib, superseded, presents (le maximum de chaque)
    d3d12_arena     peak_end (le maximum)
    tout événement  kind et t (durée du run, dernier événement)

Bibliothèque standard seulement ; s'exécute sous `python -I`.

Usage :
    python -I tools/trace_footprint.py <trace.jsonl> --runtime-commit <sha> --out <trace_footprint.json>
        [--game-version 1.0.2.1]

Codes de sortie : 0 rapport écrit, 1 trace inutilisable, 2 usage.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import os
import re
import sys

SCHEMA = 1
GIB = 1 << 30
MIN_WINDOW = 4 * GIB
COMPLETE_PRESENTS = 600


class TraceError(Exception):
    pass


def size_value(raw, where: str) -> int:
    """Taille d'un événement : un entier JSON ou une chaîne hexadécimale « 0x… » (format des événements xmem_*)."""
    if isinstance(raw, bool):
        raise TraceError(f"{where} : booléen au lieu d'une taille")
    if isinstance(raw, int):
        value = raw
    elif isinstance(raw, str) and re.fullmatch(r"0[xX][0-9a-fA-F]+|[0-9]+", raw):
        value = int(raw, 0)
    else:
        raise TraceError(f"{where} : taille illisible {raw!r}")
    if not 0 <= value < (1 << 64):
        raise TraceError(f"{where} : taille hors de 64 bits")
    return value


def ceil_gib(value: int) -> int:
    return -(-value // GIB) * GIB


def required_window(f: int, fixed_end_gib: int | None) -> int:
    """S_req = max(4 Gio, ceil_Gio(1,25 * F), fixed_end_gib Gio). 1,25 * F en entiers exacts : F + ceil(F / 4)."""
    scaled = f + -(-f // 4)
    return max(MIN_WINDOW, ceil_gib(scaled), (fixed_end_gib or 0) * GIB)


def read_trace(path: str) -> dict:
    peaks = {"graphic_peak": 0, "phys_peak": 0, "superseded": 0, "presents": 0, "layer_arena_peak_end": 0}
    fixed_end = None
    footprint_events = 0
    duration = 0.0
    last_kind = None
    with open(path, "r", encoding="utf-8") as trace:
        for number, line in enumerate(trace, 1):
            line = line.strip()
            if not line:
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError as error:
                raise TraceError(f"ligne {number} : JSON invalide ({error.msg})") from None
            if not isinstance(event, dict) or not isinstance(event.get("kind"), str):
                raise TraceError(f"ligne {number} : objet sans « kind »")
            kind = event["kind"]
            last_kind = kind
            t = event.get("t")
            if isinstance(t, (int, float)) and not isinstance(t, bool) and math.isfinite(t):
                duration = max(duration, float(t))
            where = f"ligne {number} ({kind})"
            if kind == "xmem_footprint":
                footprint_events += 1
                for key in ("graphic_peak", "phys_peak", "superseded", "presents"):
                    if key in event:
                        peaks[key] = max(peaks[key], size_value(event[key], f"{where}.{key}"))
                if event.get("fixed_max_end_gib") is not None:
                    end = size_value(event["fixed_max_end_gib"], f"{where}.fixed_max_end_gib")
                    if end > 0:   # 0 : aucune adresse imposée (le schéma veut null, pas 0)
                        fixed_end = end if fixed_end is None else max(fixed_end, end)
            elif kind == "d3d12_arena" and "peak_end" in event:
                peaks["layer_arena_peak_end"] = max(peaks["layer_arena_peak_end"],
                                                    size_value(event["peak_end"], f"{where}.peak_end"))
    if footprint_events == 0:
        raise TraceError("aucun événement xmem_footprint : la trace vient d'un runtime sans les événements de "
                         "l'Étape 2 (fiche de conception, section 3)")
    return {"peaks": peaks, "fixed_end": fixed_end, "duration": duration, "last_kind": last_kind or "trace_open"}


def sha256_file(path: str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def build_report(trace: str, runtime_commit: str, game_version: str) -> dict:
    data = read_trace(trace)
    peaks = data["peaks"]
    f = peaks["graphic_peak"] + peaks["layer_arena_peak_end"]
    report = {
        "schema": SCHEMA,
        "game_version": game_version,
        "runtime_commit": runtime_commit,
        "trace_sha256": sha256_file(trace),
        "run": {
            "duration_s": round(data["duration"], 3),
            "presents": peaks["presents"],
            "last_kind": data["last_kind"],
        },
        "graphic_peak": peaks["graphic_peak"],
        "layer_arena_peak_end": peaks["layer_arena_peak_end"],
        "phys_peak": peaks["phys_peak"],
        "fixed_max_end_gib": data["fixed_end"],
        "superseded": peaks["superseded"],
        "F": f,
        "S_req": required_window(f, data["fixed_end"]),
        "complete": peaks["presents"] >= COMPLETE_PRESENTS,
    }
    check_report(report)
    return report


def check_report(r: dict) -> None:
    """Les deux égalités que le schéma JSON ne peut pas exprimer, plus les bornes du schéma."""
    if r["F"] != r["graphic_peak"] + r["layer_arena_peak_end"]:
        raise TraceError("incohérence interne : F")
    if r["S_req"] != required_window(r["F"], r["fixed_max_end_gib"]):
        raise TraceError("incohérence interne : S_req")
    if r["S_req"] < MIN_WINDOW or r["S_req"] % GIB:
        raise TraceError("incohérence interne : S_req hors schéma")
    if r["complete"] and r["run"]["presents"] < COMPLETE_PRESENTS:
        raise TraceError("incohérence interne : complete")


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("trace", help="fichier de `gta6rt --trace`")
    parser.add_argument("--out", required=True, help="trace_footprint.json à écrire")
    parser.add_argument("--runtime-commit", required=True, help="commit du runtime qui a produit la trace")
    parser.add_argument("--game-version", default="1.0.2.1")
    args = parser.parse_args(argv)
    if not re.fullmatch(r"[0-9a-f]{7,40}", args.runtime_commit):
        parser.error("--runtime-commit : 7 à 40 chiffres hexadécimaux minuscules")
    if not re.fullmatch(r"[0-9]+(\.[0-9]+){3}", args.game_version):
        parser.error("--game-version : quatre nombres séparés par des points")
    if os.path.abspath(args.out) == os.path.abspath(args.trace):
        parser.error("--out écraserait la trace")
    try:
        report = build_report(args.trace, args.runtime_commit, args.game_version)
    except (OSError, TraceError) as error:
        print(f"trace_footprint : {error}", file=sys.stderr)
        return 1
    with open(args.out, "w", encoding="utf-8", newline="\n") as out:
        json.dump(report, out, indent=2, ensure_ascii=False)
        out.write("\n")
    gib = report["S_req"] // GIB
    state = "complet" if report["complete"] else "borne basse (moins de 600 présentations)"
    print(f"F = {report['F']} octets, S_req = {gib} Gio ({state})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
