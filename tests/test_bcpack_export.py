"""Export synthetic RDS5/ETPF textures through the real rpf9dump command.

Run with an already built exporter:
    python -I tests/test_bcpack_export.py --rpf9dump <rpf9dump.exe or rpf9dump.dll>

RECITY_RPF9DUMP can also point to that binary for unittest discovery.
"""
import argparse
import json
import os
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_bcpack import (
    _deint4, _deint_n, _pack_ix_pair, _zig, bptc, encode_bc1_blocks,
    encode_bc7_mode6_blocks, encode_lanes, tables,
)
from test_ttpf_mips import pack_etpf_record, retile_to, ttpf


PAGE = 4096
ROOT = Path(__file__).resolve().parents[1]
DEFAULT_DUMP = ROOT / "tools" / "rpf9dump" / "bin" / "Release" / "net8.0" / "rpf9dump.dll"
BC_FORMATS = {1: 71, 3: 77, 4: 80, 5: 83}


def inverse(table):
    return {value: index for index, value in enumerate(table)}


def pair_codes(block, pair_table):
    indices = int.from_bytes(block[2:8], "little")
    for row in range(4):
        offset = row * 12
        yield tuple(pair_table[((indices >> shift) & 7, (indices >> (shift + 3)) & 7)]
                    for shift in (offset, offset + 6))


def rgb565_components(colour):
    return (colour >> 11, (colour >> 5) & 63, colour & 31)


def delta_code(value, base, modulus):
    half = modulus // 2
    return _zig((value - base + half) % modulus - half)


def history_distance(index):
    if index % 17 == 0:
        return 0
    if index >= 129 and index % 7 == 0:
        return 129
    return min(index, 3)


def encode_bcpack(codec, data):
    """Encode known BC blocks without using the decoder to get expected bytes."""
    if codec == 1:
        return encode_bc1_blocks(data, ref_dists=[history_distance(i) for i in range(len(data) // 8)])

    block_bytes = 8 if codec == 4 else 16
    pairs = inverse({3: tables.BC3_ALPHA_PAIR, 4: tables.BC4_PAIR, 5: tables.BC5_PAIR}[codec])
    quads = inverse(tables.BC3_COLOUR_QUADRANT)
    defaults = {3: (128, 128, 0, 0, 0, 0, 0, 0), 4: (128, 128), 5: (128, 128, 128, 128)}
    lanes = [[] for _ in range(12)]
    history = []

    for index, start in enumerate(range(0, len(data), block_bytes)):
        block = data[start:start + block_bytes]
        distance = history_distance(index)
        encoded_distance = _zig(distance if distance < 128 else distance - 256)
        reference = history[index - distance] if distance else defaults[codec]
        if codec == 4:
            lanes[0].append(encoded_distance)
            lanes[1].append(0)
        else:
            lanes[0].extend(_deint4(encoded_distance))
            lanes[1].extend((0, 0))
        if codec == 4:
            endpoints = (block[0], block[1])
            for lane, value, base in zip(lanes[2:4], endpoints, reference):
                lane.append(delta_code(value, base, 256))
            for row, (left, right) in enumerate(pair_codes(block, pairs)):
                lanes[4 + 2 * row].append(left)
                lanes[5 + 2 * row].append(right)
        elif codec == 5:
            endpoints = (block[0], block[1], block[8], block[9])
            for channel in range(2):
                first = 2 * channel
                lanes[2 + channel].extend(delta_code(endpoints[i], reference[i], 256)
                                          for i in (first, first + 1))
                for row, pair in enumerate(pair_codes(block[8 * channel:], pairs)):
                    lanes[4 + 4 * channel + row].extend(pair)
        else:
            c0, c1, r0, r1, r2, r3 = struct.unpack_from("<HHBBBB", block, 8)
            endpoints = (block[0], block[1], *rgb565_components(c0), *rgb565_components(c1))
            lanes[2].extend(delta_code(endpoints[i], reference[i], 256) for i in (0, 1))
            for row, pair in enumerate(pair_codes(block, pairs)):
                lanes[3 + row].extend(pair)
            for component, modulus in enumerate((32, 64, 32)):
                indices = (2 + component, 5 + component)
                lanes[7 + component].extend(delta_code(endpoints[i], reference[i], modulus)
                                             for i in indices)
            for lane, (first, second) in zip(lanes[10:12], ((r0, r1), (r2, r3))):
                lane.extend((quads[(first & 15) | ((second & 15) << 4)],
                             quads[(first >> 4) | ((second >> 4) << 4)]))
        history.append(endpoints)

    return encode_lanes(lanes, codec, q=[(lane + codec) % 8 for lane in range(12)])


def dds_header(width, height, fmt, mips, top_size):
    """Expected 2D block-compressed DDS_HEADER and DDS_HEADER_DXT10."""
    flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | 0x80000
    caps = 0x1000 | (0x8 | 0x400000 if mips > 1 else 0)
    return (
        struct.pack("<4s7I", b"DDS ", 124, flags, height, width, top_size, 0, mips)
        + bytes(11 * 4)
        + struct.pack("<II4s5I", 32, 0x4, b"DX10", 0, 0, 0, 0, 0)
        + struct.pack("<5I", caps, 0, 0, 0, 0)
        + struct.pack("<5I", fmt, 3, 0, 1, 0)
    )


def write_pool(path, records, chunks, *, packed_chunks=None, truncate_first_chunk=False):
    """Write the RDS5 chunk map, ETPF634 descriptors and synthetic payloads."""
    count = len(chunks) + 2
    etpf = (24 + (count - 1) * 8 + 255) & ~255
    source = etpf + PAGE
    virtual = PAGE
    entries = []
    payloads = []
    for index, (codec, raw) in enumerate(chunks):
        assert raw and len(raw) % PAGE == 0
        if packed_chunks is not None and index in packed_chunks:
            packed = packed_chunks[index]
        elif codec == 0:
            packed = raw
        elif codec == 8:
            packed = zlib.compress(raw)
        else:
            packed = encode_bcpack(codec, raw)
        if index == 0 and truncate_first_chunk:
            packed = packed[:1]
        pad = (-len(packed)) % 256
        entries.append(source // 256 | codec << 26 | (virtual // PAGE) << 30 | pad << 52)
        payloads.append(packed + bytes(pad))
        source += len(packed) + pad
        virtual += len(raw)
    entries.append(source // 256 | (virtual // PAGE) << 30)

    header = bytearray(etpf + PAGE)
    struct.pack_into("<4sIQII", header, 0, b"RDS5", count, virtual | (22 << 56), (count + 31) // 32, 0)
    struct.pack_into(f"<{len(entries)}Q", header, 24, *entries)
    struct.pack_into("<4sIII", header, etpf, b"ETPF", 634, len(records), len(records) * 24)
    for index, record in enumerate(records):
        start = etpf + 16 + index * 16
        header[start:start + 16] = record
        key_at = etpf + 16 + 16 * len(records) + 8 * index
        struct.pack_into("<Q", header, key_at, 0x1234567890ABCDEF + index)
    path.write_bytes(header + b"".join(payloads))


def build_fixture(path):
    records = []
    chunks = []
    expected = []
    base = PAGE
    cases = (
        (1, 127, 95, 5, 2),
        (3, 95, 63, 4, 2),
        (4, 87, 95, 4, 2),
        (5, 123, 95, 5, 2),
        (3, 159, 95, 5, 2),
        (4, 87, 95, 4, 2),
        (1, 19, 23, 1, 0),
        (5, 31, 17, 1, 2),
    )
    for index, (codec, width, height, mips, mode) in enumerate(cases):
        fmt = BC_FORMATS[codec]
        layout = ttpf.surface_layout(width, height, fmt, mips, ttpf.tile_bytes(mode))
        block_bytes = 8 if codec in (1, 4) else 16
        raw = bytearray(layout["size"])
        random_blocks = random.Random(0xBC2026 + index)
        linear_mips = []
        for mip in layout["mips"]:
            level = mip["index"]
            mip_width = (max(1, width >> level) + 3) // 4
            mip_height = (max(1, height >> level) + 3) // 4
            assert (mip_width, mip_height) == (mip["blocks_w"], mip["blocks_h"])
            linear_mip = random_blocks.randbytes(mip_width * mip_height * block_bytes)
            retile_to(layout, mip, linear_mip, raw)
            linear_mips.append(linear_mip)
        records.append(pack_etpf_record(width, height, mips, 0, fmt, 1, 1, mode, base))
        top = layout["mips"][0]["offset"]
        if index == 4:
            # The top mip spans raw, zlib and BCPack pages. Lower mips share a BCPack chunk.
            chunks.extend(((codec, bytes(raw[:top])), (0, bytes(raw[top:top + PAGE])),
                           (8, bytes(raw[top + PAGE:top + 2 * PAGE])),
                           (codec, bytes(raw[top + 2 * PAGE:]))))
        elif index == 5:
            # The stock raw/zlib path can export the top mip of this chain.
            chunks.extend(((codec, bytes(raw[:top])), (0, bytes(raw[top:]))))
        else:
            chunks.append((0 if index == 6 else codec, bytes(raw)))
        expected.append((width, height, fmt, linear_mips))
        base += len(raw)
    write_pool(path, records, chunks)
    return expected


def pack_bptc_block(codec, endpoints, indices):
    """Pack the standard BC6H mode-11 or BC7 mode-6 block directly."""
    if codec == 6:
        fields = [(3, 5), *((value, 10) for value in endpoints)]
    else:
        channels = (endpoints[0] >> 1, endpoints[1] >> 1, *endpoints[2:])
        fields = [(1 << 6, 7), *((value, 7) for value in channels)]
        fields.extend((value & 1, 1) for value in endpoints[:2])
    fields.extend((value, 3 if i == 0 else 4) for i, value in enumerate(indices))
    bits = offset = 0
    for value, width in fields:
        assert 0 <= value < (1 << width)
        bits |= value << offset
        offset += width
    assert offset == 128
    return bits.to_bytes(16, "little")


def build_bptc_chunk(codec):
    slot = 17 if codec == 6 else 11
    seed_indices = (3, 7, 11, 15, 2, 6, 10, 14, 1, 5, 9, 13, 0, 4, 8, 12)
    if codec == 6:
        seed_endpoints = (0x080, 0x100, 0x180, 0x155, 0x2AA, 0x310)
        row = [(base << 6, other, 0, 0) for base, other in zip(seed_endpoints[:3], seed_endpoints[3:])]
        history = dict(endpointHistory={slot: row}, indexHistory={slot: seed_indices},
                       endpointClass={slot: 3}, indexClass={slot: 3})
        signature = (10, 0)
    else:
        seed_endpoints = (0x65, 0x92, 0x3A, 0x1F, 0x51, 0x24, 0x70, 0x61)
        left = (seed_endpoints[0], *(v << 1 for v in seed_endpoints[2::2]))
        right = (seed_endpoints[1], *(v << 1 for v in seed_endpoints[3::2]))
        history = dict(historyEndpoints={slot: (left + right) * 3},
                       historyEndpointBits={slot: [8] * 24}, historyEndpointConfirmedBits={slot: [8] * 24},
                       historyIndices={slot: seed_indices + (0,) * 16},
                       historyIndexBits={slot: [4] * 32}, historyIndexConfirmedBits={slot: [4] * 32})
        table = bptc.load_bc7()
        rank = table["config"].index((6, 0, 0, 0))
        signature = divmod(table["rank_of"].index(rank), 16)

    # One 4-KiB tile. Both predictors start at the supplied slot, then reference
    # the preceding block. Four nonzero deltas propagate to the visible blocks.
    lanes = [[0] * (2 * (PAGE // 16)) for _ in range(16)]
    endpoints, indices = list(seed_endpoints), list(seed_indices)
    tiled = bytearray()
    for block in range(PAGE // 16):
        at = 2 * block
        lanes[1][at:at + 2] = _deint4(256 - slot if block == 0 else 1)
        lanes[15][at:at + 2] = signature
        if block in (1, 96, 128, 129):
            lanes[2][at:at + 2] = _deint_n(_zig(1), 8) if codec == 6 else [_zig(1), 0]
            lanes[11][at] = _pack_ix_pair(0, _zig(-1), 0)
            endpoints[0] += 1
            indices[1] -= 1
        tiled.extend(pack_bptc_block(codec, endpoints, indices))

    # 4x8, two mips, SW_4KB_S. The two top-mip blocks are at 0x800
    # and 0x810, and the lower mip's only block is at 0x600 in the same tile.
    mips = [bytes(tiled[0x800:0x820]), bytes(tiled[0x600:0x610])]
    return bytes(tiled), encode_lanes(lanes, codec), mips, slot, history


def build_bptc_fixture(path):
    records, chunks, packed_chunks, expected, history, blocked = [], [], {}, [], {}, {}
    seeded = {6: build_bptc_chunk(6), 7: build_bptc_chunk(7)}
    base = PAGE
    for codec, fmt in ((6, 95), (0, 71), (7, 98), (7, 99), (6, 96)):
        index = len(records)
        if fmt in (95, 96, 98):
            width, height, mips = 4, 8, 2
            tiled, packed_chunks[index], linear_mips, slot, table = seeded[codec]
            name = "BC6H" if codec == 6 else "BC7"
            history[name.lower()] = table
            blocked[index] = (name, slot)
        else:
            width, height, mips = 4, 4, 1
            if fmt == 71:
                block = bytes.fromhex("00f8e007e4e4e4e4")
            else:
                block = pack_bptc_block(7, (122, 181, 23, 57, 59, 71, 5, 76), (2,) * 16)
            tiled = block * (PAGE // len(block))
            if codec == 7:
                packed_chunks[index] = encode_bc7_mode6_blocks(tiled)
            linear_mips = [block]
        records.append(pack_etpf_record(width, height, mips, 0, fmt, 1, 1, 2, base))
        chunks.append((codec, tiled))
        expected.append((width, height, fmt, linear_mips))
        base += len(tiled)
    write_pool(path, records, chunks, packed_chunks=packed_chunks)
    return expected, history, blocked


class BcpackExportTest(unittest.TestCase):
    def setUp(self):
        explicit = os.getenv("RECITY_RPF9DUMP")
        binary = Path(explicit).resolve() if explicit else DEFAULT_DUMP
        if not explicit and not binary.is_file():
            self.skipTest("build rpf9dump or set RECITY_RPF9DUMP to its binary")
        self.assertTrue(binary.is_file(), f"rpf9dump binary is missing: {binary}")
        self.command = ["dotnet", str(binary)] if binary.suffix.lower() == ".dll" else [str(binary)]
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.folder = Path(scratch.name)

    def run_dump(self, pool, expected_exit=0, *, history=None, expected_version=None):
        environment = os.environ.copy()
        environment.setdefault("RECITY_PYTHON", sys.executable)
        command = [*self.command, "ttpf", str(pool), str(self.folder / "out")]
        if history is not None:
            command.extend(("--history", str(history)))
        result = subprocess.run(command,
                                env=environment, capture_output=True, text=True, encoding="utf-8",
                                errors="replace", timeout=120)
        console = f"{result.stdout}\n{result.stderr}"
        self.assertEqual(result.returncode, expected_exit, console)
        out = self.folder / "out" / pool.stem
        manifest = json.loads((out / "manifest.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["Count"], len(manifest["Textures"]))
        if expected_version is not None:
            self.assertEqual(manifest["TtpfExportVersion"], expected_version)
        return out, manifest["Textures"], console

    def test_bc1_bc3_bc4_bc5_export_full_dds(self):
        pool = self.folder / "synthetic.ttpf"
        expected = build_fixture(pool)
        out, rows, console = self.run_dump(pool)
        self.assertEqual(len(rows), len(expected))
        for index, (row, (width, height, fmt, linear_mips)) in enumerate(zip(rows, expected)):
            with self.subTest(index=index, dxgi=fmt):
                self.assertEqual((row["Index"], row["Width"], row["Height"], row["DxgiFormat"]),
                                 (index, width, height, fmt))
                self.assertIsNotNone(row["File"], f"{row['Limitation']}\n{console}")
                self.assertEqual((row["BaseMipLevel"], row["Mips"], row["SourceMips"]),
                                 (0, len(linear_mips), len(linear_mips)), row)
                data = (out / row["File"]).read_bytes()
                header = dds_header(width, height, fmt, len(linear_mips), len(linear_mips[0]))
                self.assertTrue(data[:148] == header, f"DDS header differs: {data[:148].hex()}")
                offset = 148
                for level, linear in enumerate(linear_mips):
                    end = offset + len(linear)
                    self.assertTrue(data[offset:end] == linear, f"DDS mip {level} differs")
                    offset = end
                self.assertEqual(len(data), offset)
        self.assertIn(f"ok={len(expected)} fail=0 skip=0", console)

    def assert_bptc_results(self, out, rows, console, expected, blocked, *, preserved=None):
        self.assertEqual(len(rows), len(expected))
        published = []
        for index, (row, (width, height, fmt, linear_mips)) in enumerate(zip(rows, expected)):
            with self.subTest(index=index, dxgi=fmt):
                self.assertEqual((row["Index"], row["Width"], row["Height"], row["DxgiFormat"]),
                                 (index, width, height, fmt))
                if index in blocked:
                    codec, slot = blocked[index]
                    self.assertIsNone(row["File"], row)
                    self.assertIsNotNone(row["Limitation"], row)
                    self.assertRegex(row["Limitation"], rf"{codec}\b.*\bhistory entry {slot}\b")
                    self.assertIn(f"fail {index}:", console)
                else:
                    self.assertIsNone(row["Limitation"], row)
                    self.assertIsNotNone(row["File"], row)
                    self.assertEqual((row["BaseMipLevel"], row["Mips"], row["SourceMips"]),
                                     (0, len(linear_mips), len(linear_mips)), row)
                    header = dds_header(width, height, fmt, len(linear_mips), len(linear_mips[0]))
                    self.assertEqual((out / row["File"]).read_bytes(), header + b"".join(linear_mips))
                    published.append(row["File"])
        for filename, previous in (preserved or {}).items():
            self.assertEqual((out / filename).read_bytes(), previous)
            published.append(filename)
        self.assertCountEqual([path.name for path in out.glob("*.dds")], published)
        self.assertIn(f"ok={len(rows) - len(blocked)} fail={len(blocked)} skip=0", console)

    def test_bptc_dds_export_with_confirmed_history(self):
        pool = self.folder / "confirmed.ttpf"
        expected, history, blocked = build_bptc_fixture(pool)
        table = self.folder / "confirmed history.json"
        table.write_text(json.dumps(history), encoding="utf-8")
        out, rows, console = self.run_dump(pool, history=table, expected_version=3)
        self.assert_bptc_results(out, rows, console, expected, {})

        preserved = {rows[i]["File"]: (out / rows[i]["File"]).read_bytes() for i in blocked}
        out, rows, console = self.run_dump(pool, expected_exit=1, expected_version=0)
        self.assert_bptc_results(out, rows, console, expected, blocked, preserved=preserved)

    def test_missing_bptc_history_fails_only_dependent_textures(self):
        pool = self.folder / "missing.ttpf"
        expected, _, blocked = build_bptc_fixture(pool)
        out, rows, console = self.run_dump(pool, expected_exit=1, expected_version=0)
        self.assert_bptc_results(out, rows, console, expected, blocked)
        self.assertIn("--history", console)

    def test_bc6h_uses_only_observed_endpoint_precision(self):
        pool = self.folder / "precision.ttpf"
        expected, history, blocked = build_bptc_fixture(pool)
        section = history["bc6h"]
        slot = 17
        del section["endpointClass"]
        depths = [[10, 10, 0, 0] for _ in range(3)]
        section["endpointConfirmedBits"] = {slot: depths}
        # Deliberately change unobserved bits in the calibration values.
        section["endpointHistory"][slot] = [(w | 63, x, 48, 19) for w, x, _, _ in section["endpointHistory"][slot]]
        table = self.folder / "precision.json"
        table.write_text(json.dumps(history), encoding="utf-8")
        out, rows, console = self.run_dump(pool, history=table, expected_version=3)
        self.assert_bptc_results(out, rows, console, expected, {})
        dependent = {i: info for i, info in blocked.items() if info[0] == "BC6H"}
        preserved = {rows[i]["File"]: (out / rows[i]["File"]).read_bytes() for i in dependent}

        depths[2][0] = 9
        section["endpointClass"] = {slot: 3}
        table.write_text(json.dumps(history), encoding="utf-8")
        out, rows, console = self.run_dump(pool, history=table, expected_version=0, expected_exit=1)
        self.assert_bptc_results(out, rows, console, expected, dependent, preserved=preserved)
        self.assertIn("B.w needs 10 confirmed bits, has 9", console)

    def test_incomplete_bc7_table_preserves_other_dds(self):
        pool = self.folder / "incomplete.ttpf"
        expected, history, blocked = build_bptc_fixture(pool)
        table = self.folder / "history.json"
        history["bc7"]["historyEndpoints"][11] = None
        table.write_text(json.dumps(history), encoding="utf-8")
        out, rows, console = self.run_dump(pool, expected_exit=1, history=table, expected_version=0)
        self.assert_bptc_results(out, rows, console, expected, {2: blocked[2]})

        # With an unreadable section even the table metadata is unusable. A self-contained
        # BC7 texture still has all of its predictors and must continue to export.
        table.write_text(json.dumps({**history, "bc7": []}), encoding="utf-8")
        out, rows, console = self.run_dump(pool, expected_exit=1, history=table, expected_version=0)
        self.assertIn("bc7: expected a JSON object", rows[2]["Limitation"])
        self.assertIsNone(rows[2]["File"])
        self.assertIn("ok=4 fail=1 skip=0", console)
        for i in (0, 1, 3, 4):
            width, height, fmt, mips = expected[i]
            header = dds_header(width, height, fmt, len(mips), len(mips[0]))
            self.assertEqual((out / rows[i]["File"]).read_bytes(), header + b"".join(mips))

    def test_truncated_bcpack_chunk_cannot_publish_a_dds(self):
        pool = self.folder / "truncated.ttpf"
        record = pack_etpf_record(32, 32, 1, 0, 71, 1, 1, 2, PAGE)
        write_pool(pool, [record], [(1, bytes(PAGE))], truncate_first_chunk=True)
        out, rows, console = self.run_dump(pool, expected_exit=1)
        self.assertEqual(len(rows), 1)
        self.assertIsNone(rows[0]["File"])
        self.assertIn("BCPack", rows[0]["Limitation"])
        self.assertEqual(list(out.glob("*.dds")), [])
        self.assertIn("ok=0 fail=1 skip=0", console)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--rpf9dump", type=Path)
    options, unittest_args = parser.parse_known_args()
    if options.rpf9dump is not None:
        os.environ["RECITY_RPF9DUMP"] = str(options.rpf9dump)
    unittest.main(argv=[sys.argv[0], *unittest_args])
