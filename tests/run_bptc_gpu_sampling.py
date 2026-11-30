"""Export four history-backed TTPF records and pass their verified DDSs to the GPU test."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_bcpack_export import (
    DEFAULT_DUMP, PAGE, build_bptc_chunk, dds_header, pack_etpf_record, write_pool,
)


def sample(folder, exporter, executable, shader_dir):
    pool = folder / "sampling.ttpf"
    records, chunks, packed, history, expected = [], [], {}, {}, []
    for index, (codec, fmt) in enumerate(((6, 95), (6, 96), (7, 98), (7, 99))):
        raw, packed[index], mips, _, table = build_bptc_chunk(codec)
        records.append(pack_etpf_record(4, 8, 2, 0, fmt, 1, 1, 2, PAGE * (index + 1)))
        chunks.append((codec, raw))
        history["bc6h" if codec == 6 else "bc7"] = table
        expected.append(dds_header(4, 8, fmt, 2, 32) + b"".join(mips))
    write_pool(pool, records, chunks, packed_chunks=packed)
    sidecar = folder / "history.json"
    sidecar.write_text(json.dumps(history), encoding="utf-8")

    command = ["dotnet", str(exporter)] if exporter.suffix.lower() == ".dll" else [str(exporter)]
    subprocess.run([*command, "ttpf", pool, folder / "out", "--history", sidecar],
                   env={**os.environ, "RECITY_PYTHON": sys.executable}, check=True, timeout=120)
    out = folder / "out" / pool.stem
    manifest = json.loads((out / "manifest.json").read_text(encoding="utf-8"))
    rows = sorted(manifest["Textures"], key=lambda row: row["Index"])
    if [row["Index"] for row in rows] != list(range(len(expected))):
        raise ValueError("incomplete DDS manifest")
    paths = []
    for row, reference in zip(rows, expected):
        path = out / row["File"]
        if path.read_bytes() != reference:
            raise ValueError(f"{path.name} differs from the independently packed DDS")
        paths.append(path)
    print("Four exported DDSs match the packed reference, including both mips", flush=True)
    return subprocess.run([executable, "--sample-bptc-dds", shader_dir, *paths]).returncode


if __name__ == "__main__":
    explicit = os.environ.get("RECITY_RPF9DUMP")
    exporter = Path(explicit).resolve() if explicit else DEFAULT_DUMP
    if not explicit and not exporter.is_file():
        print("skip: build rpf9dump or set RECITY_RPF9DUMP to its binary")
        sys.exit(77)
    with tempfile.TemporaryDirectory() as scratch:
        sys.exit(sample(Path(scratch), exporter, *sys.argv[1:]))
