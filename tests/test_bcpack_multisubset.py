"""Held-out multi-subset BC bytes and full DDS exports through the real command.

Run python -I tests/test_bcpack_multisubset.py -v with RECITY_RPF9DUMP set
to the current build's executable or DLL. No game assets are used.
"""
import copy
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "tools"), str(ROOT / "tests")]
import bcpack
import bcpack_calibrate as calibration
import bcpack_tables_bptc as bptc
from test_bcpack import _deint4, _deint_n, _pack_ix_pair, _zig, encode_lanes
import test_bcpack_export as export

# Standard BC6H mode codes; standard BC7 field layouts (subsets, RGB, A, p-bit count, index).
BC6 = (0, 1, 2, 6, 10, 14, 18, 22, 26, 30)
BC7 = {0: (3, 4, 0, 6, 3), 1: (2, 6, 0, 2, 3), 2: (3, 5, 0, 0, 2),
       3: (2, 7, 0, 4, 2), 7: (2, 5, 5, 4, 2)}
MODES = [(6, m) for m in range(1, 11)] + [(7, m) for m in BC7]
SIZE = 4096
ANCHOR = 97


def chunk(codec, mode, run, *, partition=7):
    # Start with random standard-format *bytes*. Fix only the mode/partition and
    # toggle two specified bits of the ordinary wire layout for later blocks.
    # Neither the decoder nor the history reader manufactures the golden bytes.
    seed = int.from_bytes(hashlib.sha256(f"BC fixture/{codec}/{mode}".encode()).digest()[:16], "little")
    if codec == 6:
        code = BC6[mode - 1]
        seed = seed & ~(3 if mode <= 2 else 31) | code
        seed = seed & ~(31 << 77) | partition << 77
        ep_bit, ix_bit, ep_step = 5, 82, 1
        sig = mode - 1, partition
    else:
        subsets, cb, ab, pbits, ib = BC7[mode]
        pb = 4 if mode == 0 else 6
        ep_bit = mode + 1 + pb
        seed = seed & ~((1 << ep_bit) - 1) | (1 << mode) | (partition << (mode + 1))
        ix_bit = ep_bit + subsets * 2 * (3 * cb + ab) + pbits
        ep_step = 2 if pbits else 1
        table = bptc.load_bc7()
        rank = table["config"].index((mode, partition, 0, 0))
        sig = divmod(table["rank_of"].index(rank), 16)
    ep_slot, ix_slot = 41 + mode, 71 + mode
    lanes = [[0] * 512 for _ in range(16)]
    states = []
    expected = []
    for i in range(256):
        a = 2 * i
        # Train and held-out chunks have different references and different deltas.
        # Endpoint and index paths can lead to different parents or external slots.
        ref_e = i - 1 - ((i + run) % 3)
        ref_i = i - 1 - ((i + 2 * run) % 4)
        de = 256 + i - ep_slot if ref_e < 0 else i - ref_e
        di = 256 + i - ix_slot if ref_i < 0 else i - ref_i
        lanes[0][a:a + 2] = _deint4(_zig(((de - di + 128) % 256) - 128))
        lanes[1][a:a + 2] = _deint4(di)
        lanes[15][a:a + 2] = sig
        # Four possible 128-bit expected blocks, covering both independent bits.
        e, x = ((i // 3 + run) % 2, (i // 5 + i + run // 2) % 2)
        prev_e = states[ref_e][0] if ref_e >= 0 else 0
        prev_x = states[ref_i][1] if ref_i >= 0 else 0
        dz = (e - prev_e) * (-1 if seed >> ep_bit & 1 else 1) * ep_step
        dx = (x - prev_x) * (-1 if seed >> ix_bit & 1 else 1)
        lanes[2][a:a + 2] = _deint_n(_zig(dz), 8) if codec == 6 else (_zig(dz), 0)
        lanes[11][a] = _pack_ix_pair(_zig(dx), 0, 0)
        states.append((e, x))
        expected.append((seed ^ (e << ep_bit) ^ (x << ix_bit)).to_bytes(16, "little"))
    return encode_lanes(lanes, codec), expected


class MultiSubsetTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.samples = {}
        cls.observations = []
        for codec, mode in MODES:
            train, known = chunk(codec, mode, 0)
            raw, expected = chunk(codec, mode, 3)
            obs = calibration.observe(train, codec, SIZE, ANCHOR, known[ANCHOR])
            cls.samples[codec, mode] = (raw, expected, train, known[ANCHOR], obs)
            cls.observations.extend(obs)
        cls.history = calibration.history_from(cls.observations)

    def test_held_out_blocks(self):
        for (codec, mode), (raw, expected, train, anchor, _) in self.samples.items():
            with self.subTest(codec=codec, mode=mode):
                self.assertNotEqual(train, raw)
                self.assertEqual(len(set(expected)), 4)
                self.assertGreater(len(set(expected) - {anchor}), 0)
                self.assertEqual(bcpack.decode(raw, codec, SIZE, history=self.history),
                                 b"".join(expected))

    def test_missing_and_partial_precision(self):
        for (codec, mode), (raw, _, _, _, obs) in self.samples.items():
            for o in obs:
                _, endpoint, slot, _, depths, _ = o
                with self.subTest(codec=codec, mode=mode, endpoint=endpoint):
                    hist = calibration.history_from(obs)
                    sec = hist["bc6h" if codec == 6 else "bc7"]
                    k = str(slot)
                    if codec == 6:
                        f = ("endpoint" if endpoint else "index") + "ConfirmedBits"
                        if endpoint:
                            sec[f][k][-1][-1] -= 1
                        else:
                            sec[f][k][15] -= 1
                    else:
                        f = "history" + ("Endpoint" if endpoint else "Index") + "ConfirmedBits"
                        sec[f][k][max(i for i, d in enumerate(depths) if d)] -= 1
                    with self.assertRaisesRegex(bcpack.BcpackProvisionalError,
                                                "unconfirmed" if codec == 7 else "confirmed bits"):
                        bcpack.decode(raw, codec, SIZE, history=hist)
                    with self.assertRaises(bcpack.BcpackProvisionalError):
                        bcpack.decode(raw, codec, SIZE)

    def test_index_precision_backward_compatibility(self):
        hist = copy.deepcopy(self.history)
        sec = hist["bc6h"]
        k = str(71 + 1)
        self.assertEqual(len(bptc.load_bc6h(hist)), 4)
        self.assertEqual(len(bptc.load_bc6h(hist, include_endpoint_bits=True)), 5)
        self.assertEqual(bptc.load_bc6h(hist, include_index_bits=True)[-1][int(k)], (3,) * 16)
        # Legacy tables with full class 3 continue to work; malformed precision cannot upgrade one.
        sec["indexClass"] = {k: 3}
        del sec["indexConfirmedBits"][k]
        raw, expected, *_ = self.samples[6, 1]
        self.assertEqual(bcpack.decode(raw, 6, SIZE, history=hist), b"".join(expected))
        for invalid in ([3] * 15, [True] * 16, [5] * 16, None):
            with self.subTest(invalid=invalid):
                sec["indexConfirmedBits"][k] = invalid
                with self.assertRaises(bcpack.BcpackProvisionalError):
                    bcpack.decode(raw, 6, SIZE, history=hist)
        sec["indexConfirmedBits"][k] = [3] * 16
        lanes = [[0, 0] for _ in range(16)]
        lanes[1] = list(_deint4(256 - int(k)))
        lanes[0] = list(_deint4(_zig(int(k))))  # zero endpoint distance
        lanes[15][0] = 10  # BC6H mode 11 requires four index bits per pixel.
        with self.assertRaisesRegex(bcpack.BcpackProvisionalError, "needs 4 confirmed bits, has 3"):
            bcpack.decode(encode_lanes(lanes, 6), 6, 16, history=hist)

    def test_bad_anchors_and_conflicts(self):
        codec, mode = 7, 1
        _, _, train, anchor, obs = self.samples[codec, mode]
        changed = bytearray(anchor)
        changed[0] ^= 1 << (mode + 1)
        with self.assertRaisesRegex(ValueError, "partition"):
            calibration.observe(train, codec, SIZE, ANCHOR, changed)
        other = copy.deepcopy(obs)
        other[0][3][0] ^= 128
        with self.assertRaisesRegex(ValueError, "conflicting"):
            calibration.history_from(obs + other)

    def test_every_endpoint_and_index_lane(self):
        # Known standard bytes with zero endpoints and indices let us check each
        # modular subtraction and left shift directly, including shared BC7 lanes.
        widths6 = [(10, 5, 5, 5), (7, 6, 6, 6), (11, 5, 4, 4), (11, 4, 5, 4),
                   (11, 4, 4, 5), (9, 5, 5, 5), (8, 6, 5, 5), (8, 5, 6, 5),
                   (8, 5, 5, 6), (6, 6, 6, 6)]
        for codec, mode in MODES:
            with self.subTest(codec=codec, mode=mode):
                lanes = [[0, 0] for _ in range(16)]
                lanes[1] = list(_deint4(128))
                if codec == 6:
                    lanes[15] = [mode - 1, 19]
                    golden = BC6[mode - 1] | 19 << 77
                    base, *delta_bits = widths6[mode - 1]
                    wanted = []
                    for c, width in enumerate(delta_bits):
                        deltas = (7 + c, -9 + c, 3 - c, -1 - c)
                        lanes[2 + c] = list(_deint_n(_zig(deltas[0]), 8))
                        lanes[5 + c] = list(_deint_n(_zig(deltas[1]), 5))
                        lanes[8 + c] = [_zig(v) for v in deltas[2:]]
                        wanted.extend(((-v) % (1 << w)) << (depth - w)
                                      for v, w, depth in zip(deltas, (base, width, width, width), (16, 10, 6, 6)))
                    ib = 3
                else:
                    part = 11 if mode == 0 else 23
                    table = bptc.load_bc7()
                    rank = table["config"].index((mode, part, 0, 0))
                    self.assertNotIn(rank, table["inferred"])
                    lanes[15] = list(divmod(table["rank_of"].index(rank), 16))
                    golden = (1 << mode) | (part << (mode + 1))
                    subsets, cb, ab, pbits, ib = BC7[mode]
                    route = ((2, 3, 4, 5), (6, 7, 8, 9), (10, 5, 9, -1))
                    wanted = [0] * 24
                    for s in range(subsets):
                        for e in range(2):
                            for c, width in enumerate((cb + bool(pbits), cb, cb, ab)):
                                if width:
                                    lane = route[s][c]
                                    delta = (1 if e else -1) * (1 + lane % 3)
                                    lanes[lane][e] = _zig(delta)
                                    wanted[8 * s + 4 * e + c] = ((-delta) % (1 << width)) << (8 - width)
                deltas = [(1 if i % 2 else -1) * (1 + i % 3) for i in range(16)]
                for y in range(4):
                    for k in range(2):
                        i = 4 * y + 2 * k
                        lanes[11 + y][k] = _pack_ix_pair(_zig(deltas[i]), _zig(deltas[i + 1]), y)
                obs = calibration.observe(encode_lanes(lanes, codec), codec, 16, 0, golden.to_bytes(16, "little"))
                self.assertEqual(obs[0][3], wanted)
                expected_ix = [((-d) % (1 << ib)) << (4 - ib) for d in deltas]
                self.assertEqual(obs[1][3], expected_ix + ([0] * 16 if codec == 7 else []))
                self.assertEqual(bcpack.decode(encode_lanes(lanes, codec), codec, 16,
                                               history=calibration.history_from(obs)), golden.to_bytes(16, "little"))

    def test_inferred_signatures(self):
        table = bptc.load_bc7()
        self.assertEqual(len(table["inferred"]), 10)
        for rank in table["inferred"]:
            with self.subTest(rank=rank):
                lanes = [[0, 0] for _ in range(16)]
                lanes[15] = list(divmod(table["rank_of"].index(rank), 16))
                packed = encode_lanes(lanes, 7)
                with self.assertRaisesRegex(ValueError, "unconfirmed signature"):
                    calibration.observe(packed, 7, 16, 0, bytes(16))
                with self.assertRaisesRegex(bcpack.BcpackProvisionalError, "inferred"):
                    bcpack.decode(packed, 7, 16, history=self.history)

    def test_mixed_mode_link_and_zero_predictor(self):
        lanes = [[0] * 4 for _ in range(16)]
        lanes[15] = [0, 0, 1, 0]
        lanes[1][2:] = _deint4(1)
        golden = (1).to_bytes(16, "little")
        with self.assertRaisesRegex(ValueError, "crosses modes"):
            calibration.observe(encode_lanes(lanes, 6), 6, 32, 1, golden)
        lanes = [[0, 0] for _ in range(16)]
        self.assertEqual(calibration.observe(encode_lanes(lanes, 6), 6, 16, 0, bytes(16)), [])
        with self.assertRaisesRegex(ValueError, "zero predictor"):
            calibration.observe(encode_lanes(lanes, 6), 6, 16, 0, (1 << 5).to_bytes(16, "little"))

    def test_export_held_out_dds(self):
        binary = Path(os.environ.get("RECITY_RPF9DUMP", export.DEFAULT_DUMP)).resolve()
        self.assertTrue(binary.is_file(), f"build rpf9dump and set RECITY_RPF9DUMP: {binary}")
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            records, chunks, packed, golden = [], [], {}, []
            history_path = folder / "history.json"
            args = [sys.executable, "-I", str(ROOT / "tools" / "bcpack_calibrate.py")]
            for index, (codec, mode) in enumerate(MODES):
                raw, expect, train, anchor, _ = self.samples[codec, mode]
                source = folder / f"train-{codec}-{mode}.chunk"
                source.write_bytes(train)
                args.extend(("--sample", str(codec), str(source), str(SIZE), str(ANCHOR), anchor.hex()))
                fmt = 95 if codec == 6 else 98
                records.append(export.pack_etpf_record(4, 8, 2, 0, fmt, 1, 1, 2, (index + 1) * SIZE))
                chunks.append((codec, b"".join(expect)))
                packed[index] = raw
                golden.append(export.dds_header(4, 8, fmt, 2, 32) + expect[128] + expect[129] + expect[96])
            subprocess.run([*args, "--out", str(history_path)], check=True, timeout=120)
            self.assertEqual(json.loads(history_path.read_text()), self.history)
            pool = folder / "heldout.ttpf"
            export.write_pool(pool, records, chunks, packed_chunks=packed)
            cmd = ["dotnet", str(binary)] if binary.suffix == ".dll" else [str(binary)]
            env = dict(os.environ, RECITY_PYTHON=sys.executable)
            out = folder / "out"
            proc = subprocess.run([*cmd, "ttpf", str(pool), str(out), "--history", str(history_path)],
                                  env=env, capture_output=True, text=True, timeout=120)
            self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
            dest = out / pool.stem
            rows = json.loads((dest / "manifest.json").read_text(encoding="utf-8"))["Textures"]
            self.assertEqual(len(rows), len(MODES))
            for row, wanted in zip(rows, golden):
                with self.subTest(codec_mode=MODES[row["Index"]]):
                    self.assertTrue(row["File"], row)
                    self.assertEqual((dest / row["File"]).read_bytes(), wanted)


if __name__ == "__main__":
    unittest.main()
