"""Index the original inputs of validated graphics modules for offline PSO lookup."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fssm_unpack  # noqa: E402


def read_source(path: Path, magic: bytes) -> bytes | None:
    try:
        data = path.read_bytes()
    except FileNotFoundError:
        return None
    if not data.startswith(magic):
        raise ValueError(f"unexpected shader format in {path}")
    return data


def dxbc_embeds_fssm(dxbc: bytes, digest: str) -> bool:
    for selection in ("last", "first"):
        try:
            fssm, _ = fssm_unpack.unpack(dxbc, payload=selection)
        except (ValueError, struct.error, zlib.error):
            continue
        if fssm and fssm.startswith(b"FSSM") and hashlib.sha256(fssm).hexdigest() == digest:
            return True
    return False


def write_lookup(dxbc_dir: str | Path, spirv_dir: str | Path) -> int:
    """Join the carve and validated translation indexes, then publish lookup.tsv atomically."""
    dxbc_dir, spirv_dir = Path(dxbc_dir), Path(spirv_dir)
    with (dxbc_dir / "index.json").open(encoding="utf-8") as source:
        carved = json.load(source)
    with (spirv_dir / "index.json").open(encoding="utf-8") as source:
        translated = json.load(source)

    extracted = (dxbc_dir / "fssm_index.json").is_file()
    matches = {}
    for entry in carved:
        stage = entry["stage"]
        if stage not in ("vs", "ps"):
            continue
        filename = entry["file"]
        if not filename.endswith(".dxbc") or any(c in filename for c in '\\/:\t\r\n\0'):
            raise ValueError(f"invalid carved shader filename {filename!r}")
        name = filename[:-5]
        module = name + ".spv"
        metadata = translated.get(name, {})
        if metadata.get("stage") != stage or not (spirv_dir / module).is_file():
            continue
        # The FSSM sidecar is the payload that was unpacked and translated for this name.
        # A container may have another payload that never went through translation.
        dxbc = read_source(dxbc_dir / filename, b"DXBC")
        fssm = read_source(dxbc_dir / "fssm" / (name + ".fssm"), b"FSSM")
        expected = metadata.get("fssm_sha256")
        fssm_key = None
        if fssm is not None:
            digest = hashlib.sha256(fssm).hexdigest()
            if expected is not None and digest != expected:
                raise ValueError(f"FSSM for {name} differs from the validated translation's input")
            expected = digest
            fssm_key = (digest, len(fssm))
        dxbc_key = None
        if dxbc is not None:
            if expected is None and extracted:
                raise ValueError(f"FSSM selection for {filename} cannot be verified without its sidecar or hash")
            if expected is not None and not dxbc_embeds_fssm(dxbc, expected):
                raise ValueError(f"{filename} does not contain the FSSM selected for translation")
            dxbc_key = (hashlib.sha256(dxbc).hexdigest(), len(dxbc))
        for identity in (dxbc_key, fssm_key):
            if identity is None:
                continue
            modules = matches.setdefault((stage, *identity), [])
            # Identical modules can share a key. Distinct modules for the same key
            # are kept so the runtime can reject an ambiguous lookup.
            if module not in modules and not any(
                (spirv_dir / module).read_bytes() == (spirv_dir / other).read_bytes() for other in modules
            ):
                modules.append(module)

    output = tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", newline="\n", dir=spirv_dir,
                                         prefix="lookup-", suffix=".tmp", delete=False)
    temp = Path(output.name)
    try:
        with output:
            for (stage, digest, size), modules in sorted(matches.items()):
                for module in sorted(modules):
                    output.write(f"{stage}\t{digest}\t{size}\t{module}\n")
        os.replace(temp, spirv_dir / "lookup.tsv")
    finally:
        temp.unlink(missing_ok=True)
    return sum(len(modules) for modules in matches.values())


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dxbc_dir", help="carved DXBC files, index.json and fssm/ sidecars")
    parser.add_argument("spirv_dir", help="validated SPIR-V modules and translation index.json")
    args = parser.parse_args()
    try:
        count = write_lookup(args.dxbc_dir, args.spirv_dir)
    except (OSError, ValueError) as error:
        parser.exit(1, f"ERROR: shader lookup: {error}\n")
    print(f"{count} shader lookup entries")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
