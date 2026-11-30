"""Tests for tools/ttpf_mips.py: tile modes, mip-tail layout, BC decode, metric, and a
synthetic RDS5/ETPF pool round trip. No game data is used.

    python -I tests/test_ttpf_mips.py
"""
import importlib.util
import json
import os
import struct
import sys
import tempfile
import unittest
import zlib

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOL = os.path.join(ROOT, "tools", "ttpf_mips.py")
spec = importlib.util.spec_from_file_location("ttpf_mips", TOOL)
ttpf = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ttpf)


def rgb565(r, g, b):
    return ((r * 31 // 255) << 11) | ((g * 63 // 255) << 5) | (b * 31 // 255)


def solid_bc1(color):
    c = rgb565(*color)
    return struct.pack("<HHI", c, c, 0)


def solid_bc4(v):
    return bytes([v, v, 0, 0, 0, 0, 0, 0])


def solid_bc5(r, g):
    return solid_bc4(r) + solid_bc4(g)


def retile_to(layout, mip, linear, out, base_offset=0):
    pat = (ttpf.PATTERNS_4K if layout["tile"] == 4096 else ttpf.PATTERNS_64K)[
        {1: 0, 2: 1, 4: 2, 8: 3, 16: 4}[layout["element_bytes"]]]
    eb = layout["element_bytes"]
    bw, bh = layout["block_w"], layout["block_h"]
    mip_off = base_offset + mip["offset"]
    for y in range(mip["blocks_h"]):
        for x in range(mip["blocks_w"]):
            off = ((y // bh) * (mip["padded_w"] // bw) + x // bw) * layout["tile"]
            for bit, s in enumerate(pat):
                if s > 0:
                    off |= (((x + mip["tile_x"]) >> (s - 1)) & 1) << bit
                elif s < 0:
                    off |= (((y + mip["tile_y"]) >> (-s - 1)) & 1) << bit
            at = (y * mip["blocks_w"] + x) * eb
            out[mip_off + off:mip_off + off + eb] = linear[at:at + eb]


def retile_volume(layout, linear):
    eb = layout["element_bytes"]
    pat = ttpf.VOLUME_PATTERNS_4K[{1: 0, 2: 1, 4: 2, 8: 3, 16: 4}[eb]]
    bw, bh, bd = layout["block_w"], layout["block_h"], layout["block_d"]
    mip = layout["mips"][0]
    w, h, d = mip["blocks_w"], mip["blocks_h"], mip["blocks_d"]
    tiles_x = mip["padded_w"] // bw
    out = bytearray(layout["size"])
    for z in range(d):
        z_base = (z // bd) * layout["z_tile_stride"]
        z_in_tile = 0
        for bit, s in enumerate(pat):
            if s >= 101:
                z_in_tile |= ((z >> (s - 101)) & 1) << bit
        for y in range(h):
            y_tile = (y // bh) * tiles_x
            y_in_tile = z_in_tile
            for bit, s in enumerate(pat):
                if s < 0:
                    y_in_tile |= ((y >> (-s - 1)) & 1) << bit
            for x in range(w):
                off = z_base + (y_tile + x // bw) * layout["tile"] + y_in_tile
                for bit, s in enumerate(pat):
                    if 0 < s < 100:
                        off |= ((x >> (s - 1)) & 1) << bit
                at = ((z * h + y) * w + x) * eb
                out[off:off + eb] = linear[at:at + eb]
    return bytes(out)


def solid_chain(layout, fmt=71, color_fn=None):
    """Build block-linear bytes for every mip; each block is one solid BC1/BC4/BC5 colour."""
    eb = layout["element_bytes"]
    out = {}
    # Smooth gradient at the top level; every lower mip is the 2x2 block mean.
    top = layout["mips"][0]
    colours = {}
    for y in range(top["blocks_h"]):
        for x in range(top["blocks_w"]):
            if color_fn is not None:
                colours[(0, x, y)] = color_fn(x, y, top["blocks_w"], top["blocks_h"])
            else:
                colours[(0, x, y)] = (min(255, x * 255 // max(1, top["blocks_w"] - 1)),
                                      min(255, y * 255 // max(1, top["blocks_h"] - 1)), 128)
    for m in range(1, len(layout["mips"])):
        pm = layout["mips"][m - 1]
        cm = layout["mips"][m]
        for y in range(cm["blocks_h"]):
            for x in range(cm["blocks_w"]):
                acc = [0, 0, 0]
                n = 0
                for dy in range(2):
                    for dx in range(2):
                        px, py = min(pm["blocks_w"] - 1, 2 * x + dx), min(pm["blocks_h"] - 1, 2 * y + dy)
                        q = colours[(m - 1, px, py)]
                        for k in range(3):
                            acc[k] += q[k]
                        n += 1
                colours[(m, x, y)] = tuple(a // n for a in acc)
    for mip in layout["mips"]:
        buf = bytearray(mip["blocks_w"] * mip["blocks_h"] * eb)
        for y in range(mip["blocks_h"]):
            for x in range(mip["blocks_w"]):
                at = (y * mip["blocks_w"] + x) * eb
                c = colours[(mip["index"], x, y)]
                if fmt == 80:
                    blk = solid_bc4(c[0])
                elif fmt == 83:
                    blk = solid_bc5(c[0], c[1])
                else:
                    blk = solid_bc1(c)[:eb].ljust(eb, b"\0")
                buf[at:at + eb] = blk
        out[mip["index"]] = bytes(buf)
    return out


def write_rds5_pool(path, records, chunks, codec=8):
    """Write a synthetic RDS5/ETPF pool with raw or zlib chunks."""
    count = len(chunks) + 2
    table_end = 24 + (count - 1) * 8
    etpf = ttpf.align(table_end, 256)
    area = len(records) * 24
    metadata = 16 + area + len(records) * 32
    padded = ttpf.align(metadata, 4096)

    source = etpf + padded
    virt = padded
    entries = []
    packed_chunks = []
    for raw in chunks:
        assert len(raw) % 4096 == 0 and len(raw) > 0
        packed_payload = zlib.compress(raw, 9) if codec == 8 else raw
        pad = (-len(packed_payload)) % 256
        entries.append((source // 256) | (codec << 26) | ((virt // 4096) << 30) | (pad << 52))
        packed_chunks.append((source, packed_payload))
        source += len(packed_payload) + pad
        virt += len(raw)

    vsize = virt
    entries.append((source // 256) | ((vsize // 4096) << 30))

    header = bytearray(24)
    header[0:4] = b"RDS5"
    struct.pack_into("<I", header, 4, count)
    struct.pack_into("<Q", header, 8, vsize | (22 << 56))
    struct.pack_into("<I", header, 16, (count + 31) // 32)
    struct.pack_into("<I", header, 20, 0)

    blob = bytearray(source)
    blob[0:24] = header
    for i, e in enumerate(entries):
        struct.pack_into("<Q", blob, 24 + i * 8, e)
    blob[etpf:etpf + 4] = b"ETPF"
    struct.pack_into("<III", blob, etpf + 4, 634, len(records), area)
    for i, rec in enumerate(records):
        blob[etpf + 16 + i * 16:etpf + 16 + (i + 1) * 16] = rec
        struct.pack_into("<Q", blob, etpf + 16 + len(records) * 16 + i * 8, 0x1234567890ABCDEF + i)
    for src, payload in packed_chunks:
        blob[src:src + len(payload)] = payload
    with open(path, "wb") as f:
        f.write(blob)
    return padded


def pack_etpf_record(width, height, packed_mips, non_tail, fmt, depth, dimension, mode,
                     base, meta=0, extra=0):
    a = (width - 1) | ((height - 1) << 14) | ((packed_mips & 0xF) << 28)
    b = non_tail | (fmt << 3) | ((depth - 1) << 10) | (dimension << 21) | (mode << 23)
    c = (base // 4096) | (meta << 21)
    return struct.pack("<IIII", a, b, c, extra)


def build_pool(path, width=256, height=256, mips=7, non_tail=1, fmt=71, mode=4,
               meta=0x103, extra=0, packed=6):
    layout = ttpf.surface_layout(width, height, fmt, mips, ttpf.tile_bytes(mode))
    linear = solid_chain(layout, fmt)
    payload = bytearray(layout["size"])
    for mip in layout["mips"]:
        retile_to(layout, mip, linear[mip["index"]], payload)
    packed_payload = zlib.compress(bytes(payload), 9)
    pad = (-len(packed_payload)) % 256
    count = 3
    table_end = 24 + (count - 1) * 8
    etpf = ttpf.align(table_end, 256)
    metadata = 16 + 24 + 32
    padded = ttpf.align(metadata, 4096)
    source = etpf + padded
    chunk_end = source + len(packed_payload) + pad
    virt = padded
    vsize = virt + layout["size"]
    assert vsize % 4096 == 0
    entry = (source // 256) | (8 << 26) | ((virt // 4096) << 30) | (pad << 52)
    sentinel = (chunk_end // 256) | ((vsize // 4096) << 30)
    header = bytearray(24)
    header[0:4] = b"RDS5"
    struct.pack_into("<I", header, 4, count)
    struct.pack_into("<Q", header, 8, vsize | (22 << 56))
    struct.pack_into("<I", header, 16, (count + 31) // 32)
    struct.pack_into("<I", header, 20, 0)
    a = (width - 1) | ((height - 1) << 14) | ((packed & 0xF) << 28)
    b = non_tail | (fmt << 3) | (1 << 21) | (mode << 23)
    c = (virt // 4096) | (meta << 21)
    record = struct.pack("<IIII", a, b, c, extra) + struct.pack("<Q", 0x1234567890ABCDEF)
    blob = bytearray(chunk_end)
    blob[0:24] = header
    struct.pack_into("<QQ", blob, 24, entry, sentinel)
    blob[etpf:etpf + 4] = b"ETPF"
    struct.pack_into("<III", blob, etpf + 4, 634, 1, 24)
    blob[etpf + 16:etpf + 16 + 24] = record
    blob[source:source + len(packed_payload)] = packed_payload
    with open(path, "wb") as f:
        f.write(blob)
    return layout


class Rgba16PoolTest(unittest.TestCase):
    # SHA-256 of the full zero-padded tiled allocations written coordinate by
    # coordinate by AMD PAL AddrLib at c5e800072a32 (Navi21, 64 bpp).
    profiles = (
        (4, 4, 1, 2, "bf8870e8cea9ef7d204be2c07d79f890dd37a17c712c6b8c8085fbb19cff9eaf"),
        (8, 4, 4, 2, "b638aa92aac0f73468bec4ba382ea8e975d0bc9e39f324abaa9e7016690325ab"),
        (128, 4, 8, 0, "0a35adc35b48af816a6327fa36538856147329f688edb8170cf5dd3e94891e5a"),
        (67, 35, 7, 2, "d7806dc3d78c8227a96fc473c28fc830b048f01784654563cfb75560a1552b0d"),
        (129, 67, 8, 0, "b72837afcd29eb5f3c0b128ddf1918e9aeef2f7ab67b53dea0e1ba3590cbccbb"),
    )

    def test_odd_mip_chains_match_addrlib(self):
        import hashlib
        from pathlib import Path
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            for width, height, levels, mode, digest in self.profiles:
                layout = ttpf.surface_layout(width, height, 11, levels, ttpf.tile_bytes(mode))
                tiled = bytearray(layout["size"])
                payload = bytearray()
                for level, mip in enumerate(layout["mips"]):
                    linear = bytearray()
                    for y in range(max(1, height >> level)):
                        for x in range(max(1, width >> level)):
                            value = 0x1235 + 109 * x + 2657 * y + 7919 * level
                            linear += struct.pack("<4H", *((value + 17401 * c) & 0xffff for c in range(4)))
                    retile_to(layout, mip, linear, tiled)
                    payload.extend(linear)
                self.assertEqual(hashlib.sha256(tiled).hexdigest(), digest)
                header = bytearray(148)
                header[:4] = b"DDS "
                struct.pack_into("<7I", header, 4, 124, 0x2100f, height, width, width * 8, 0, levels)
                struct.pack_into("<II4s", header, 76, 32, 4, b"DX10")
                struct.pack_into("<I", header, 108, 0x401008 if levels > 1 else 0x1000)
                struct.pack_into("<5I", header, 128, 11, 3, 0, 1, 0)
                record = pack_etpf_record(width, height, levels, 0, 11, 1, 1, mode, 4096)
                for codec in (0, 8):
                    with self.subTest(mode=mode, codec=codec):
                        path = folder / f"rgba16-{width}-{mode}-{codec}.ttpf"
                        out = path.with_suffix(".dds")
                        write_rds5_pool(path, [record], [tiled], codec=codec)
                        pool = ttpf.Pool(path)
                        try:
                            self.assertEqual(ttpf.export(pool, 0, out), 0)
                        finally:
                            pool.close()
                        self.assertEqual(out.read_bytes(), header + payload)

    def test_unverified_auxiliary_descriptor_is_refused(self):
        from pathlib import Path
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "aux.ttpf"
            record = pack_etpf_record(8, 8, 1, 0, 11, 1, 1, 2, 4096, meta=1)
            write_rds5_pool(path, [record], [bytes(4096)])
            pool = ttpf.Pool(path)
            try:
                self.assertEqual(ttpf.export(pool, 0, path.with_suffix(".dds")), 2)
                self.assertFalse(path.with_suffix(".dds").exists())
            finally:
                pool.close()


class TileModeTest(unittest.TestCase):
    def test_mode_is_flag_plus_tile_mode(self):
        self.assertEqual([ttpf.tile_mode(m) for m in (0, 1, 2, 4, 5, 6, 7, 32, 34, 36, 38)],
                         [0, 0, 1, 2, 2, 3, 3, 0, 1, 2, 3])
        self.assertEqual([ttpf.tile_bytes(m) for m in (0, 1, 2, 4, 32, 34)],
                         [65536, 65536, 4096, 4096, 65536, 4096])


class LayoutTest(unittest.TestCase):
    def test_known_bc1_chain_sizes(self):
        lay = ttpf.surface_layout(256, 256, 71, 7, 4096)
        self.assertEqual(lay["first_tail"], 2)
        self.assertEqual(lay["size"], 45056)
        self.assertEqual([m["region"] for m in lay["mips"]],
                         [32768, 8192, 4096, 4096, 4096, 4096, 4096])
        self.assertEqual([m["offset"] for m in lay["mips"][:2]], [12288, 4096])
        # 16x16 pixels = 4x4 blocks at in-tile origin (16, 0)
        self.assertEqual((lay["mips"][2]["blocks_w"], lay["mips"][2]["blocks_h"]), (16, 16))
        self.assertEqual((lay["mips"][2]["tile_x"], lay["mips"][2]["tile_y"]), (16, 0))

    def test_validated_1024_chain(self):
        lay = ttpf.surface_layout(1024, 1024, 71, 9, 4096)
        self.assertEqual(lay["first_tail"], 4)
        self.assertEqual(lay["size"], 700416)
        self.assertEqual([m["region"] for m in lay["mips"][:4]],
                         [524288, 131072, 32768, 8192])
        self.assertEqual(lay["mips"][4]["tile_x"], 16)
        self.assertEqual(lay["mips"][4]["tile_y"], 0)

    def test_64k_tile_mode(self):
        lay = ttpf.surface_layout(1024, 1024, 98, 9, 65536)
        self.assertEqual(lay["size"], 1441792)
        self.assertEqual(lay["first_tail"], 3)
        self.assertEqual(lay["tile"], 65536)

    def test_bad_mip_count(self):
        with self.assertRaises(ttpf.LayoutError):
            ttpf.surface_layout(64, 64, 71, 20, 4096)


class BcDecodeTest(unittest.TestCase):
    def test_bc1_solid_block(self):
        block = solid_bc1((255, 0, 0))
        px = ttpf.decode_pixels(71, block, 1, 1)
        self.assertEqual(len(px), 16)
        self.assertGreater(px[0][0], 250)
        self.assertLess(px[0][1], 8)

    def test_bc1_four_colour_mode(self):
        # c0=white > c1=black: index 0 -> white, index 3 -> (c0 + 2*c1)/3
        white = ttpf.decode_pixels(71, struct.pack("<HHI", 0xFFFF, 0x0000, 0), 1, 1)
        self.assertGreater(white[0][0], 250)
        dark = ttpf.decode_pixels(71, struct.pack("<HHI", 0xFFFF, 0x0000, 0xFFFFFFFF), 1, 1)
        self.assertLess(dark[0][0], 100)

    def test_bc3_colour_ignores_endpoint_order_but_bc1_does_not(self):
        # Row selectors 0, 1, 2, 3 (0xE4); BC3 = alpha half + the same colour half.
        for c0, c1, bc1_row, bc3_row in (
                (0x0000, 0xFFFF, [0.0, 255.0, 127.5, 0.0], [0.0, 255.0, 85.0, 170.0]),
                (0xFFFF, 0xFFFF, [255.0, 255.0, 255.0, 0.0], [255.0] * 4)):
            colour = struct.pack("<HHI", c0, c1, 0xE4E4E4E4)
            with self.subTest(c0=c0, c1=c1):
                bc1 = ttpf.decode_pixels(71, colour, 1, 1)
                bc3 = ttpf.decode_pixels(77, solid_bc4(255) + colour, 1, 1)
                self.assertEqual([p[0] for p in bc1[:4]], bc1_row)
                self.assertEqual([p[0] for p in bc3[:4]], bc3_row)

    def test_metric_rewards_the_true_downsample(self):
        parent = [(0.0, 0.0, 0.0), (255.0, 0.0, 0.0), (0.0, 255.0, 0.0), (0.0, 0.0, 255.0)]
        child = [(63.75, 63.75, 63.75)]
        self.assertLess(ttpf.mean_abs_error(ttpf.downsample2(parent, 2, 2), child), 1.0)
        wrong = [(0.0, 255.0, 0.0)]
        self.assertGreater(ttpf.mean_abs_error(ttpf.downsample2(parent, 2, 2), wrong), 50)

    def test_bc4_and_bc5_interpolation_modes(self):
        # BC4 8-value mode (e0=210 > e1=70): index 0 -> 210, index 1 -> 70, index 2 -> (6*210+70)//7 = 190
        bits8 = 0 | (1 << 3) | (2 << 6)
        blk8 = bytes([210, 70]) + bits8.to_bytes(6, "little")
        px8 = ttpf.decode_pixels(80, blk8, 1, 1)
        self.assertEqual(px8[0], (210.0, 210.0, 210.0))
        self.assertEqual(px8[1], (70.0, 70.0, 70.0))
        self.assertEqual(px8[2], (190.0, 190.0, 190.0))

        # BC4 6-value mode (e0=50 <= e1=150): index 6 -> 0, index 7 -> 255
        bits6 = 0 | (1 << 3) | (6 << 6) | (7 << 9)
        blk6 = bytes([50, 150]) + bits6.to_bytes(6, "little")
        px6 = ttpf.decode_pixels(80, blk6, 1, 1)
        self.assertEqual(px6[0], (50.0, 50.0, 50.0))
        self.assertEqual(px6[1], (150.0, 150.0, 150.0))
        self.assertEqual(px6[2], (0.0, 0.0, 0.0))
        self.assertEqual(px6[3], (255.0, 255.0, 255.0))

        # BC5 (fmt=83): channel R from first BC4 block, channel G from second, B=0.0
        px5 = ttpf.decode_pixels(83, blk8 + blk6, 1, 1)
        self.assertEqual(px5[0], (210.0, 50.0, 0.0))
        self.assertEqual(px5[1], (70.0, 150.0, 0.0))
        self.assertEqual(px5[2], (190.0, 0.0, 0.0))
        self.assertEqual(px5[3], (210.0, 255.0, 0.0))

    def test_block_means_sub_block_clamping(self):
        # 4x4 block where only the top-left 2x2 texels are active; remaining 12 are zero-padded.
        pixels = []
        for y in range(4):
            for x in range(4):
                pixels.append((200.0, 100.0, 50.0) if (x < 2 and y < 2) else (0.0, 0.0, 0.0))
        clamped = ttpf.block_means(pixels, 1, 1, pixels_w=2, pixels_h=2)
        self.assertEqual(clamped, [(200.0, 100.0, 50.0)])
        unclamped = ttpf.block_means(pixels, 1, 1)
        self.assertEqual(unclamped, [(50.0, 25.0, 12.5)])


class Bc3CheckTest(unittest.TestCase):
    def run_check(self, fmt, lower_colour):
        import io
        from contextlib import redirect_stdout
        # Black then white, selector 3: the high-resolution image is uniform gray 170.
        top_colour = struct.pack("<HHI", 0, 0xFFFF, 0xFFFFFFFF)
        layout = ttpf.surface_layout(256, 256, fmt, 7, 4096)
        payload = bytearray(layout["size"])
        for mip in layout["mips"]:
            colour = top_colour if mip["index"] == 0 else lower_colour
            block = solid_bc4(255) + colour
            retile_to(layout, mip, block * (mip["blocks_w"] * mip["blocks_h"]), payload)
        record = pack_etpf_record(256, 256, 6, 1, fmt, 1, 1, 4, 4096, 0x103)
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "bc3.ttpf")
            write_rds5_pool(path, [record], [payload])
            pool = ttpf.Pool(path)
            buf = io.StringIO()
            try:
                with redirect_stdout(buf):
                    code = ttpf.check(pool, 0)
            finally:
                pool.close()
        return code, json.loads(buf.getvalue())

    def test_gray_chain_passes_whatever_the_endpoint_order(self):
        # Reversed endpoints with selector 2 describe the same gray as the top level.
        gray = struct.pack("<HHI", 0xFFFF, 0, 0xAAAAAAAA)
        for fmt in (77, 78):
            with self.subTest(fmt=fmt):
                code, result = self.run_check(fmt, gray)
                self.assertEqual(code, 0, result)
                self.assertEqual(result["chain_error"], [0.0] * 6)

    def test_black_child_under_gray_top_fails(self):
        black = struct.pack("<HHI", 0, 0, 0)
        for fmt in (77, 78):
            with self.subTest(fmt=fmt):
                code, result = self.run_check(fmt, black)
                self.assertEqual(code, 1, result)
                self.assertEqual(result["chain_error"], [170.0, 0.0, 0.0, 0.0, 0.0, 0.0])


class SyntheticPoolTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = os.path.join(self.tmp.name, "synthetic.ttpf")
        self.layout = build_pool(self.path)
        self.pool = ttpf.Pool(self.path)
        self.addCleanup(self.pool.close)

    def test_descriptor_and_layout(self):
        d = self.pool.descriptor(0)
        self.assertEqual((d["width"], d["height"], d["format"], d["mips"], d["non_tail"]),
                         (256, 256, 71, 7, 1))
        self.assertEqual(d["mode"], 4)
        a = ttpf.analyze(self.pool, 0)
        self.assertTrue(a["span_matches"])
        self.assertTrue(a["full_chain"])
        self.assertEqual(a["layout"]["first_tail"], 2)

    def test_detile_round_trip(self):
        a = ttpf.analyze(self.pool, 0)
        layout = a["layout"]
        tiled = self.pool.read_range(a["descriptor"]["base"], layout["size"])
        linear = solid_chain(layout)
        for mip in layout["mips"]:
            data = ttpf.detile(layout, mip, tiled[mip["offset"]:mip["offset"] + mip["region"]])
            self.assertEqual(data, linear[mip["index"]])

    def test_chain_metric(self):
        import io
        from contextlib import redirect_stdout
        buf = io.StringIO()
        with redirect_stdout(buf):
            code = ttpf.check(self.pool, 0)
        result = json.loads(buf.getvalue())
        self.assertEqual(code, 0, result)
        self.assertLess(result["max_error"], 4.0)
        # a wrong in-tile origin for the first tail mip must be much worse
        self.assertGreater(result["tail_origin_control"], 5 * result["max_error"])

    def test_export_full_chain(self):
        out = os.path.join(self.tmp.name, "chain.dds")
        import io
        from contextlib import redirect_stdout
        with redirect_stdout(io.StringIO()):
            self.assertEqual(ttpf.export(self.pool, 0, out), 0)
        with open(out, "rb") as f:
            data = f.read()
        self.assertEqual(data[:4], b"DDS ")
        mips = struct.unpack_from("<I", data, 28)[0]
        self.assertEqual(mips, 7)
        expected = 148 + sum(m["blocks_w"] * m["blocks_h"] * 8 for m in self.layout["mips"])
        self.assertEqual(len(data), expected)
        # payload is exactly the concatenated block-linear chain
        linear = solid_chain(self.layout)
        self.assertEqual(data[148:], b"".join(linear[m["index"]] for m in self.layout["mips"]))

    def test_scan_reports_the_whitelist_gate(self):
        # The synthetic tuple is validated, so it is not gated: the partial export is
        # the descriptor non_tail limit, not the 319-byte profile table.
        out = os.path.join(self.tmp.name, "scan.json")
        import io
        from contextlib import redirect_stdout
        with redirect_stdout(io.StringIO()):
            ttpf.scan_pools([self.path], out)
        with open(out, encoding="utf-8") as f:
            result = json.load(f)["total"]
        self.assertEqual(result["entries"], 1)
        self.assertEqual(result["whitelist_gated"], 0)
        self.assertEqual(result["reader_partial"], 1)
        self.assertEqual(result["compact_partial_rows"], 1)
        self.assertEqual(result["compact_missing_mips"], 6)
        self.assertEqual(result["compact_decodable_mips"], 6)
        self.assertEqual(result["compact_full_rows"], 1)
        self.assertEqual(result["gated_accounted"], 0)
        self.assertEqual(result["gated_tuple_distinct"], 0)
        self.assertEqual((result["after_full"], result["after_partial"],
                          result["after_skip"]), (1, 0, 0))

    def test_scan_counts_an_unlisted_tuple_as_gated(self):
        path = os.path.join(self.tmp.name, "unlisted.ttpf")
        build_pool(path, meta=0x599)
        out = os.path.join(self.tmp.name, "scan2.json")
        import io
        from contextlib import redirect_stdout
        with redirect_stdout(io.StringIO()):
            ttpf.scan_pools([path], out)
        with open(out, encoding="utf-8") as f:
            total = json.load(f)["total"]
        self.assertEqual(total["whitelist_gated"], 1)
        self.assertEqual(total["gated_layout_ok"], 1)
        self.assertEqual(total["gated_full_chain"], 1)
        self.assertEqual(total["gated_full_mips"], 7)
        self.assertEqual(total["gated_partial"], 0)
        self.assertEqual(total["gated_no_contiguous"], 0)
        self.assertEqual(total["gated_no_layout"], 0)
        self.assertEqual(total["gated_unknown_format"], 0)
        self.assertEqual(total["gated_other_layout_error"], 0)
        self.assertEqual(total["gated_span_mismatch"], 0)
        self.assertEqual(total["gated_unreadable_range"], 0)
        self.assertEqual(total["gated_accounted"], total["whitelist_gated"])
        self.assertEqual(total["gated_tuple_distinct"], 1)
        self.assertEqual((total["after_full"], total["after_partial"],
                          total["after_skip"]), (1, 0, 0))

    def test_scan_reports_the_rejected_tuple(self):
        path = os.path.join(self.tmp.name, "tuple.ttpf")
        build_pool(path, meta=0x599)
        out = os.path.join(self.tmp.name, "scan3.json")
        import io
        from contextlib import redirect_stdout
        with redirect_stdout(io.StringIO()):
            ttpf.scan_pools([path], out, include_tuples=True)
        with open(out, encoding="utf-8") as f:
            total = json.load(f)["total"]
        self.assertEqual(total["gated_tuples"],
                         [{"tuple": [4, 256, 256, 7, 1, 8], "count": 1}])

    def test_scan_buckets_an_unknown_element_size(self):
        path = os.path.join(self.tmp.name, "unknown-format.ttpf")
        build_pool(path, meta=0x599)
        # DXGI_FORMAT_UNKNOWN has no element size.
        etpf = ttpf.align(24 + 2 * 8, 256)
        at = etpf + 16 + 4
        with open(path, "r+b") as f:
            f.seek(at)
            b = struct.unpack("<I", f.read(4))[0]
            f.seek(at)
            f.write(struct.pack("<I", b & ~(0x7F << 3)))
        out = os.path.join(self.tmp.name, "scan4.json")
        import io
        from contextlib import redirect_stdout
        with redirect_stdout(io.StringIO()):
            ttpf.scan_pools([path], out)
        with open(out, encoding="utf-8") as f:
            total = json.load(f)["total"]
        self.assertEqual(total["format11"], 0)
        self.assertEqual(total["whitelist_gated"], 1)
        self.assertEqual(total["gated_layout_ok"], 0)
        self.assertEqual(total["gated_no_layout"], 1)
        self.assertEqual(total["gated_unknown_format"], 1)
        self.assertEqual(total["gated_other_layout_error"], 0)
        self.assertEqual(total["gated_accounted"], 1)
        self.assertEqual(total["gated_full_chain"], 0)
        self.assertEqual(total["after_full"], 0)
        self.assertEqual(total["after_skip"], 1)

    def test_legacy_format_156_parses_as_format_28_depth_2(self):
        # Raw 156 << 3 in the old 8-bit format view sets bit 10 (depth bit 0), so
        # the fixed 7-bit format / 11-bit depth parser reads format=28, depth=2 (2D array).
        path = os.path.join(self.tmp.name, "legacy156.ttpf")
        build_pool(path, meta=0x599)
        etpf = ttpf.align(24 + 2 * 8, 256)
        at = etpf + 16 + 4
        with open(path, "r+b") as f:
            f.seek(at)
            b = struct.unpack("<I", f.read(4))[0]
            f.seek(at)
            f.write(struct.pack("<I", (b & ~(0xFF << 3)) | (156 << 3)))
        pool = ttpf.Pool(path)
        self.addCleanup(pool.close)
        d = pool.descriptor(0)
        self.assertEqual((d["format"], d["depth"], d["dimension"]), (28, 2, 1))
        a = ttpf.analyze(pool, 0)
        self.assertEqual(a["shape"], "2d_array")


def build_bc1_bcpack_pool(path, width=64, height=64, mips=5, non_tail=1, mode=4,
                          meta=0x103, extra=0, packed=4, ref_dists=None):
    """Build a synthetic RDS5 pool whose chunk is encoded with BCPack codec 1 (BC1)."""
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    import test_bcpack as tb
    layout = ttpf.surface_layout(width, height, 71, mips, ttpf.tile_bytes(mode))
    linear = solid_chain(layout, 71)
    payload = bytearray(layout["size"])
    for mip in layout["mips"]:
        retile_to(layout, mip, linear[mip["index"]], payload)
    packed_payload = tb.encode_bc1_blocks(bytes(payload), ref_dists=ref_dists)
    pad = (-len(packed_payload)) % 256
    count = 3
    table_end = 24 + (count - 1) * 8
    etpf = ttpf.align(table_end, 256)
    metadata = 16 + 24 + 32
    padded = ttpf.align(metadata, 4096)
    source = etpf + padded
    chunk_end = source + len(packed_payload) + pad
    virt = padded
    vsize = virt + layout["size"]
    entry = (source // 256) | (1 << 26) | ((virt // 4096) << 30) | (pad << 52)
    sentinel = (chunk_end // 256) | ((vsize // 4096) << 30)
    header = bytearray(24)
    header[0:4] = b"RDS5"
    struct.pack_into("<I", header, 4, count)
    struct.pack_into("<Q", header, 8, vsize | (22 << 56))
    struct.pack_into("<I", header, 16, (count + 31) // 32)
    struct.pack_into("<I", header, 20, 0)
    a = (width - 1) | ((height - 1) << 14) | ((packed & 0xF) << 28)
    b = non_tail | (71 << 3) | (1 << 21) | (mode << 23)
    c = (virt // 4096) | (meta << 21)
    record = struct.pack("<IIII", a, b, c, extra) + struct.pack("<Q", 0xCAFEBABE12345678)
    blob = bytearray(chunk_end)
    blob[0:24] = header
    struct.pack_into("<QQ", blob, 24, entry, sentinel)
    blob[etpf:etpf + 4] = b"ETPF"
    struct.pack_into("<III", blob, etpf + 4, 634, 1, 24)
    blob[etpf + 16:etpf + 16 + 24] = record
    blob[source:source + len(packed_payload)] = packed_payload
    with open(path, "wb") as f:
        f.write(blob)
    return layout, linear, bytes(payload)


class SyntheticBcpackPoolTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def test_bc4_and_bc5_decode_pixels(self):
        bc4_blk = bytes([200, 100]) + (0).to_bytes(6, "little")
        px4 = ttpf.decode_pixels(80, bc4_blk, 1, 1)
        self.assertEqual(len(px4), 16)
        self.assertEqual(px4[0], (200.0, 200.0, 200.0))
        bc5_blk = bc4_blk + bytes([50, 25]) + (0).to_bytes(6, "little")
        px5 = ttpf.decode_pixels(83, bc5_blk, 1, 1)
        self.assertEqual(len(px5), 16)
        self.assertEqual(px5[0], (200.0, 50.0, 0.0))

    def test_bc1_bcpack_pool_check_export_and_scan(self):
        import io
        from contextlib import redirect_stdout
        path = os.path.join(self.tmp.name, "bc1_bcpack.ttpf")
        layout, linear, expected_tiled = build_bc1_bcpack_pool(path)
        pool = ttpf.Pool(path)
        self.addCleanup(pool.close)

        a = ttpf.analyze(pool, 0)
        self.assertTrue(a["full_chain"])
        self.assertEqual(a["mip_codecs"][0], [1])
        with self.assertRaises(ttpf.BcpackRequired):
            pool.read_range(a["descriptor"]["base"], layout["size"], bcpack_mode="off")
        self.assertEqual(pool.read_range(a["descriptor"]["base"], layout["size"]), expected_tiled)

        buf = io.StringIO()
        with redirect_stdout(buf):
            code = ttpf.check(pool, 0)
        res = json.loads(buf.getvalue())
        self.assertEqual(code, 0, res)
        self.assertLess(res["max_error"], 4.0)

        out_dds = os.path.join(self.tmp.name, "bc1_bcpack.dds")
        with redirect_stdout(io.StringIO()):
            self.assertEqual(ttpf.export(pool, 0, out_dds), 0)
        with open(out_dds, "rb") as f:
            dds = f.read()
        self.assertEqual(dds[148:], b"".join(linear[m["index"]] for m in layout["mips"]))

        scan_out = os.path.join(self.tmp.name, "scan_bcpack.json")
        with redirect_stdout(io.StringIO()):
            ttpf.scan_pools([path], scan_out)
        with open(scan_out, encoding="utf-8") as f:
            total = json.load(f)["total"]
        self.assertEqual((total["after_full"], total["after_skip"]), (0, 1))
        self.assertEqual((total["after_bcpack_full"], total["after_bcpack_skip"],
                          total["bcpack_unlocked_full"]), (1, 0, 1))

    def test_provisional_history_strict_refusal_and_opt_in(self):
        import io
        from contextlib import redirect_stdout
        path = os.path.join(self.tmp.name, "bc1_prov.ttpf")
        layout = ttpf.surface_layout(64, 64, 71, 5, ttpf.tile_bytes(4))
        nblocks = layout["size"] // 8
        # Block 0 references provisional entry 6 (256 + 0 - 250 = 6).
        build_bc1_bcpack_pool(path, ref_dists=[250] + [0] * (nblocks - 1))
        pool = ttpf.Pool(path)
        self.addCleanup(pool.close)

        buf = io.StringIO()
        with redirect_stdout(buf):
            code_strict = ttpf.check(pool, 0)
        self.assertEqual(code_strict, 2)
        self.assertIn("provisional BCPack history required", json.loads(buf.getvalue())["blocked"])

        buf2 = io.StringIO()
        with redirect_stdout(buf2):
            code_prov = ttpf.check(pool, 0, allow_provisional=True)
        self.assertEqual(code_prov, 0, buf2.getvalue())

    def test_bc7_bcpack_pool_export_and_scan(self):
        import io
        from contextlib import redirect_stdout
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import test_bcpack as tb

        # 64x64 DXGI 98 (BC7_UNORM, 16-byte blocks), 1 mip, 4 KiB tiles, codec 7.
        layout = ttpf.surface_layout(64, 64, 98, 1, ttpf.tile_bytes(4))
        mip = layout["mips"][0]
        nblocks = mip["blocks_w"] * mip["blocks_h"]
        # Solid mode-6 BC7 blocks with distinct per-block endpoints.
        linear = bytearray()
        for i in range(nblocks):
            r0 = (i * 5) & 0x7F
            g0 = (i * 3 + 17) & 0x7F
            b0 = (i * 7 + 31) & 0x7F
            acc = (1 << 6) | (r0 << 7) | (r0 << 14) | (g0 << 21) | (g0 << 28) | (b0 << 35) | (b0 << 42)
            acc |= (0x7F << 49) | (0x7F << 56) | (1 << 63) | (1 << 64)
            linear += acc.to_bytes(16, "little")
        payload = bytearray(layout["size"])
        retile_to(layout, mip, bytes(linear), payload)
        # Fill any unused tail padding blocks in the tile with mode-6 blocks too.
        mode6_pad = (1 << 6).to_bytes(16, "little")
        for off in range(0, len(payload), 16):
            if payload[off:off + 16] == b"\x00" * 16:
                payload[off:off + 16] = mode6_pad
        packed_payload = tb.encode_bc7_mode6_blocks(bytes(payload))

        path = os.path.join(self.tmp.name, "bc7_bcpack.ttpf")
        pad = (-len(packed_payload)) % 256
        count = 3
        table_end = 24 + (count - 1) * 8
        etpf = ttpf.align(table_end, 256)
        padded = ttpf.align(16 + 24 + 32, 4096)
        source = etpf + padded
        chunk_end = source + len(packed_payload) + pad
        virt = padded
        vsize = virt + layout["size"]
        entry = (source // 256) | (7 << 26) | ((virt // 4096) << 30) | (pad << 52)
        sentinel = (chunk_end // 256) | ((vsize // 4096) << 30)
        header = bytearray(24)
        header[0:4] = b"RDS5"
        struct.pack_into("<I", header, 4, count)
        struct.pack_into("<Q", header, 8, vsize | (22 << 56))
        struct.pack_into("<I", header, 16, (count + 31) // 32)
        a = (64 - 1) | ((64 - 1) << 14) | (0 << 28)
        b = 1 | (98 << 3) | (1 << 21) | (4 << 23)
        c = (virt // 4096) | (0x103 << 21)
        record = struct.pack("<IIII", a, b, c, 0) + struct.pack("<Q", 0xCAFEBABE87654321)
        blob = bytearray(chunk_end)
        blob[0:24] = header
        struct.pack_into("<QQ", blob, 24, entry, sentinel)
        blob[etpf:etpf + 4] = b"ETPF"
        struct.pack_into("<III", blob, etpf + 4, 634, 1, 24)
        blob[etpf + 16:etpf + 16 + 24] = record
        blob[source:source + len(packed_payload)] = packed_payload
        with open(path, "wb") as f:
            f.write(blob)

        pool = ttpf.Pool(path)
        self.addCleanup(pool.close)
        a_info = ttpf.analyze(pool, 0)
        self.assertTrue(a_info["full_chain"])
        self.assertEqual(a_info["mip_codecs"][0], [7])

        out_dds = os.path.join(self.tmp.name, "bc7_bcpack.dds")
        with redirect_stdout(io.StringIO()):
            self.assertEqual(ttpf.export(pool, 0, out_dds), 0)
        with open(out_dds, "rb") as f:
            dds = f.read()
        self.assertEqual(dds[:4], b"DDS ")
        self.assertEqual(struct.unpack_from("<I", dds, 128)[0], 98)
        self.assertEqual(dds[148:], bytes(linear))

        scan_out = os.path.join(self.tmp.name, "scan_bc7.json")
        with redirect_stdout(io.StringIO()):
            ttpf.scan_pools([path], scan_out)
        with open(scan_out, encoding="utf-8") as f:
            total = json.load(f)["total"]
        self.assertEqual((total["after_bcpack_full"], total["after_bcpack_skip"],
                          total["bcpack_unlocked_full"]), (1, 0, 1))

    def test_bc7_bcpack_external_history_cli(self):
        import io
        from contextlib import redirect_stderr, redirect_stdout
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import test_bcpack as tb

        layout = ttpf.surface_layout(64, 64, 98, 1, ttpf.tile_bytes(4))
        mip = layout["mips"][0]
        nblocks = mip["blocks_w"] * mip["blocks_h"]
        linear = bytearray()
        for i in range(nblocks):
            r0 = (i * 5 + 11) & 0x7F
            g0 = (i * 3 + 23) & 0x7F
            b0 = (i * 7 + 41) & 0x7F
            acc = (1 << 6) | (r0 << 7) | (r0 << 14) | (g0 << 21) | (g0 << 28) | (b0 << 35) | (b0 << 42)
            acc |= (0x7F << 49) | (0x7F << 56) | (1 << 63) | (1 << 64)
            linear += acc.to_bytes(16, "little")
        payload = bytearray(layout["size"])
        retile_to(layout, mip, bytes(linear), payload)
        mode6_pad = (1 << 6).to_bytes(16, "little")
        for off in range(0, len(payload), 16):
            if payload[off:off + 16] == b"\x00" * 16:
                payload[off:off + 16] = mode6_pad

        hist_k = 19
        ep_row = [0x45, 0x22 << 1, 0x33 << 1, 0x7F << 1, 0x45, 0x22 << 1, 0x33 << 1, 0x7F << 1] * 3
        packed_payload = tb.encode_bc7_mode6_blocks(bytes(payload), first_ep_history=(hist_k, ep_row))

        path = os.path.join(self.tmp.name, "bc7_hist.ttpf")
        pad = (-len(packed_payload)) % 256
        count = 3
        etpf = ttpf.align(24 + (count - 1) * 8, 256)
        padded = ttpf.align(16 + 24 + 32, 4096)
        source = etpf + padded
        chunk_end = source + len(packed_payload) + pad
        virt = padded
        vsize = virt + layout["size"]
        entry = (source // 256) | (7 << 26) | ((virt // 4096) << 30) | (pad << 52)
        sentinel = (chunk_end // 256) | ((vsize // 4096) << 30)
        header = bytearray(24)
        header[0:4] = b"RDS5"
        struct.pack_into("<I", header, 4, count)
        struct.pack_into("<Q", header, 8, vsize | (22 << 56))
        struct.pack_into("<I", header, 16, (count + 31) // 32)
        a = (64 - 1) | ((64 - 1) << 14) | (0 << 28)
        b = 1 | (98 << 3) | (1 << 21) | (4 << 23)
        c = (virt // 4096) | (0x103 << 21)
        record = struct.pack("<IIII", a, b, c, 0) + struct.pack("<Q", 0xCAFEBABE11223344)
        blob = bytearray(chunk_end)
        blob[0:24] = header
        struct.pack_into("<QQ", blob, 24, entry, sentinel)
        blob[etpf:etpf + 4] = b"ETPF"
        struct.pack_into("<III", blob, etpf + 4, 634, 1, 24)
        blob[etpf + 16:etpf + 16 + 24] = record
        blob[source:source + len(packed_payload)] = packed_payload
        with open(path, "wb") as f:
            f.write(blob)

        hist_json = os.path.join(self.tmp.name, "bc7_history.json")
        with open(hist_json, "w", encoding="utf-8") as f:
            json.dump({
                "bc7": {
                    "historyEndpoints": {str(hist_k): ep_row},
                    "historyEndpointBits": {str(hist_k): [8] * 24},
                    "historyEndpointConfirmedBits": {str(hist_k): [8] * 24},
                }
            }, f)

        out_dds = os.path.join(self.tmp.name, "bc7_hist.dds")
        # Without --history: cleanly refuses with exit 2 and --history hint.
        err = io.StringIO()
        with redirect_stdout(io.StringIO()), redirect_stderr(err):
            rc_no_hist = ttpf.main(["export", path, "0", out_dds])
        self.assertEqual(rc_no_hist, 2)
        self.assertIn("--history", err.getvalue())
        self.assertFalse(os.path.exists(out_dds))

        # With --history: strict export succeeds and matches exact linear blocks.
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            rc_ok = ttpf.main(["export", path, "0", out_dds, "--history", hist_json])
        self.assertEqual(rc_ok, 0)
        with open(out_dds, "rb") as f:
            dds = f.read()
        self.assertEqual(dds[148:], bytes(linear))

        # Missing --history path: clean exit 2, no traceback.
        err_missing = io.StringIO()
        missing = os.path.join(self.tmp.name, "nope.json")
        with redirect_stdout(io.StringIO()), redirect_stderr(err_missing):
            rc_bad = ttpf.main(["export", path, "0", out_dds, "--history", missing])
        self.assertEqual(rc_bad, 2)
        self.assertNotIn("Traceback", err_missing.getvalue())


class BadPoolTest(unittest.TestCase):
    """A truncated or unsupported pool, or an index past the pool, is a one-line error, not a traceback."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.good = os.path.join(self.tmp.name, "good.ttpf")
        build_pool(self.good)
        self.bad = os.path.join(self.tmp.name, "bad.ttpf")
        with open(self.good, "rb") as f:
            data = f.read()
        with open(self.bad, "wb") as f:
            f.write(data[:300])         # RDS5 header intact, chunk data cut off

    def run_main(self, *argv):
        import io
        from contextlib import redirect_stderr, redirect_stdout
        err = io.StringIO()
        with redirect_stdout(io.StringIO()), redirect_stderr(err):
            code = ttpf.main(list(argv))
        return code, err.getvalue()

    def test_failed_open_releases_the_file(self):
        with self.assertRaises(ValueError):
            ttpf.Pool(self.bad)
        os.remove(self.bad)             # on Windows this failed while the pool was left open and mapped

    def test_layout_check_export_name_the_bad_pool(self):
        out = os.path.join(self.tmp.name, "x.dds")
        for argv in (["layout", self.bad, "0"], ["check", self.bad, "0"], ["export", self.bad, "0", out]):
            code, err = self.run_main(*argv)
            self.assertEqual(code, 2, argv)
            self.assertIn(self.bad, err)
            self.assertNotIn("Traceback", err)
        self.assertFalse(os.path.exists(out))

    def test_scan_names_the_bad_pool(self):
        code, err = self.run_main("scan", self.good, self.bad)
        self.assertEqual(code, 2)
        self.assertIn(self.bad, err)

    def test_index_past_the_pool(self):
        for index in ("1", "-1"):
            code, err = self.run_main("layout", self.good, index)
            self.assertEqual(code, 2)
            self.assertIn("out of range", err)


class SyntheticArrayPoolTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def _build_array_pool(self, path, width=256, height=256, depth=3, fmt=83, mips=6,
                          mode=1, truncate_pages=0):
        eb = ttpf.element_bytes(fmt)
        blk = 4 if fmt in ttpf.BC_FORMATS else 1
        layout = ttpf.array_surface_layout(width, height, depth, mips, eb, blk,
                                           ttpf.tile_bytes(mode))
        payload = bytearray(layout["size"])
        linear_slices = []
        # Distinct smooth gradient per slice so slice-major control strongly disagrees.
        for s in range(depth):
            def color_fn(x, y, bw, bh, sl=s):
                base_r = (sl * 90 + 20) % 256
                base_g = (220 - sl * 80) % 256
                r = min(255, max(0, (base_r + x * 120 // max(1, bw - 1)) % 256))
                g = min(255, max(0, (base_g + y * 120 // max(1, bh - 1)) % 256))
                return (r, g, 128)
            lin = solid_chain(layout, fmt=fmt, color_fn=color_fn)
            linear_slices.append(lin)
            for mip in layout["mips"]:
                retile_to(layout, mip, lin[mip["index"]], payload,
                          base_offset=s * mip["slice_stride"])
        chunk = bytes(payload[:-truncate_pages * 4096] if truncate_pages else payload)
        base = ttpf.align(16 + 24 + 32, 4096)
        rec = pack_etpf_record(width, height, mips, 0, fmt, depth, 1, mode, base)
        write_rds5_pool(path, [rec], [chunk])
        return layout, linear_slices

    def test_2d_array_round_trip_check_export_and_scan(self):
        import io
        from contextlib import redirect_stdout
        path = os.path.join(self.tmp.name, "array_bc5.ttpf")
        layout, linear_slices = self._build_array_pool(path)
        pool = ttpf.Pool(path)
        self.addCleanup(pool.close)

        a = ttpf.analyze(pool, 0)
        self.assertEqual(a["shape"], "2d_array")
        self.assertTrue(a["span_matches"])
        self.assertTrue(a["full_chain"])
        self.assertEqual(a["layout"]["depth"], 3)

        desc = ttpf.describe(pool, 0)
        self.assertEqual(desc["shape"], "2d_array")
        self.assertEqual(desc["depth"], 3)
        self.assertEqual(desc["mips_detail"][0]["slice_stride"], layout["mips"][0]["region"])

        ok_meta, pages = ttpf.validate_chunk_metadata(pool, a["descriptor"], a["allocation_span"])
        self.assertTrue(ok_meta)
        self.assertEqual(pages, ())

        # Byte-exact mip-major detile round-trip across all slices and mips.
        tiled = pool.read_range(a["descriptor"]["base"], layout["size"])
        for s in range(3):
            for mip in layout["mips"]:
                off = mip["offset"] + s * mip["slice_stride"]
                got = ttpf.detile(layout, mip, tiled[off:off + mip["region"]])
                self.assertEqual(got, linear_slices[s][mip["index"]])

        buf = io.StringIO()
        with redirect_stdout(buf):
            rc = ttpf.check(pool, 0)
        res = json.loads(buf.getvalue())
        self.assertEqual(rc, 0, res)
        self.assertLessEqual(res["max_error"], 6.0)
        self.assertGreater(res["slice_major_control_max_error"], 5 * res["max_error"])
        self.assertGreater(res["slice_major_control_max_error"], 10.0)

        out_dds = os.path.join(self.tmp.name, "array_bc5.dds")
        with redirect_stdout(io.StringIO()):
            self.assertEqual(ttpf.export(pool, 0, out_dds), 0)
        with open(out_dds, "rb") as f:
            dds = f.read()
        self.assertEqual(dds[:4], b"DDS ")
        dxgi_fmt, dim, misc, array_size, _ = struct.unpack_from("<IIIII", dds, 128)
        self.assertEqual((dxgi_fmt, dim, misc, array_size), (83, 3, 0, 3))
        expected_payload = b"".join(
            linear_slices[s][m["index"]]
            for s in range(3)
            for m in layout["mips"]
        )
        self.assertEqual(dds[148:], expected_payload)

        scan_out = os.path.join(self.tmp.name, "scan_array.json")
        with redirect_stdout(io.StringIO()):
            ttpf.scan_pools([path], scan_out)
        with open(scan_out, encoding="utf-8") as f:
            total = json.load(f)["total"]
        self.assertEqual((total["arrays"], total["arrays_2d"], total["arrays_2d_full"]), (1, 1, 1))
        self.assertEqual((total["after_full"], total["after_skip"]), (1, 0))

    def test_2d_array_negative_controls(self):
        import io
        from contextlib import redirect_stdout, redirect_stderr

        # Unsupported array mode (mode=4 instead of mode=1) rejected.
        bad_mode = os.path.join(self.tmp.name, "array_bad_mode.ttpf")
        self._build_array_pool(bad_mode, mode=4)
        pool_m = ttpf.Pool(bad_mode)
        self.addCleanup(pool_m.close)
        am = ttpf.analyze(pool_m, 0)
        self.assertIn("unsupported 2D array mode", am["blocked"])
        with redirect_stdout(io.StringIO()):
            self.assertEqual(ttpf.check(pool_m, 0), 2)
        with redirect_stderr(io.StringIO()):
            self.assertEqual(ttpf.export(pool_m, 0, os.path.join(self.tmp.name, "bad1.dds")), 2)

        # Truncated span rejected by analyze, export, and scan_pools.
        trunc = os.path.join(self.tmp.name, "array_trunc.ttpf")
        self._build_array_pool(trunc, truncate_pages=1)
        pool_t = ttpf.Pool(trunc)
        self.addCleanup(pool_t.close)
        at = ttpf.analyze(pool_t, 0)
        self.assertFalse(at["span_matches"])
        self.assertNotIn("available", at)
        self.assertIn("allocation span", at["blocked"])
        with redirect_stderr(io.StringIO()):
            self.assertEqual(ttpf.export(pool_t, 0, os.path.join(self.tmp.name, "bad2.dds")), 2)
        scan_out = os.path.join(self.tmp.name, "scan_trunc.json")
        with redirect_stdout(io.StringIO()):
            ttpf.scan_pools([trunc], scan_out)
        with open(scan_out, encoding="utf-8") as f:
            total = json.load(f)["total"]
        self.assertEqual(total["multi_slice_layout_mismatch"], 1)
        self.assertEqual((total["after_full"], total["after_skip"]), (0, 1))


class SyntheticCubemapPoolTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def _build_cubemap_faces(self, layout, fmt=71):
        tiled_full = bytearray(layout["full_bytes"])
        linear_faces = []
        for face in range(6):
            def color_fn(x, y, bw, bh, f=face):
                r = min(255, (f * 40 + x * 180 // max(1, bw - 1)) % 256)
                g = min(255, ((5 - f) * 40 + y * 180 // max(1, bh - 1)) % 256)
                b = 32 + f * 36
                return (r, g, b)
            lin = solid_chain(layout, fmt=fmt, color_fn=color_fn)
            linear_faces.append(lin)
            for mip in layout["mips"]:
                retile_to(layout, mip, lin[mip["index"]], tiled_full,
                          base_offset=face * layout["face_size"])
        return bytes(tiled_full), linear_faces

    def _build_cubemap_pool(self, path, non_tail=0, mode=None, depth=6,
                            meta=0, extra=0, chunks_override=None):
        width, height, fmt, mips = 128, 128, 71, 6
        if mode is None:
            mode = 18 + 2 * non_tail
        if non_tail == 0:
            chunk_pages = None
        else:
            chunk_pages = (6, 18)
        layout = ttpf.cubemap_surface_layout(width, height, mips, 8, 4, non_tail, chunk_pages)
        tiled_full, linear_faces = self._build_cubemap_faces(layout, fmt=fmt)
        if chunks_override is not None:
            chunks = chunks_override
        elif non_tail == 0:
            chunks = [tiled_full]
        else:
            # Chunk 0: 6-page dummy low-res snapshot; Chunk 1: 18-page full-res 6-face cubemap.
            chunks = [b"\x5A" * (6 * 4096), tiled_full]
            if meta == 0 and extra == 0:
                # 5-bit codes: slot 0 = 6 (6 pages), slot 1 = 21 (18 pages) -> 6 | (21 << 5) = 0x2A6
                meta = 6 | (21 << 5)
        base = ttpf.align(16 + 24 + 32, 4096)
        packed_mips = mips - non_tail
        rec = pack_etpf_record(width, height, packed_mips, non_tail, fmt, depth, 2, mode,
                               base, meta=meta, extra=extra)
        write_rds5_pool(path, [rec], chunks)
        return layout, linear_faces

    def test_cubemap_mode18_and_streaming_mode20(self):
        import io
        from contextlib import redirect_stdout

        for non_tail, mode, expected_offset, expected_pages in [
            (0, 18, 0, ()),
            (1, 20, 6 * 4096, (6, 18)),
        ]:
            with self.subTest(non_tail=non_tail, mode=mode):
                path = os.path.join(self.tmp.name, f"cube_mode{mode}.ttpf")
                layout, linear_faces = self._build_cubemap_pool(path, non_tail=non_tail, mode=mode)
                pool = ttpf.Pool(path)
                self.addCleanup(pool.close)

                a = ttpf.analyze(pool, 0)
                self.assertEqual(a["shape"], "cubemap")
                self.assertTrue(a["span_matches"])
                self.assertTrue(a["full_chain"])
                self.assertEqual(a["layout"]["data_offset"], expected_offset)

                ok_meta, pages = ttpf.validate_chunk_metadata(pool, a["descriptor"], a["allocation_span"])
                self.assertTrue(ok_meta)
                self.assertEqual(pages, expected_pages)

                desc = ttpf.describe(pool, 0)
                self.assertEqual(desc["shape"], "cubemap")
                self.assertEqual(desc["data_offset"], expected_offset)
                self.assertEqual(desc["snapshots"], non_tail + 1)

                buf = io.StringIO()
                with redirect_stdout(buf):
                    rc = ttpf.check(pool, 0)
                res = json.loads(buf.getvalue())
                self.assertEqual(rc, 0, res)
                self.assertEqual(len(res["per_face_max_error"]), 6)
                self.assertLessEqual(res["max_error"], 6.0)
                self.assertGreater(res["tail_origin_control"], 5 * res["max_error"])

                out_dds = os.path.join(self.tmp.name, f"cube_mode{mode}.dds")
                with redirect_stdout(io.StringIO()):
                    self.assertEqual(ttpf.export(pool, 0, out_dds), 0)
                with open(out_dds, "rb") as f:
                    dds = f.read()
                self.assertEqual(dds[:4], b"DDS ")
                caps2 = struct.unpack_from("<I", dds, 112)[0]
                self.assertEqual(caps2 & 0xFE00, 0xFE00)
                dxgi_fmt, dim, misc, array_size, _ = struct.unpack_from("<IIIII", dds, 128)
                self.assertEqual((dxgi_fmt, dim, misc, array_size), (71, 3, 4, 1))
                expected_payload = b"".join(
                    linear_faces[face][m["index"]]
                    for face in range(6)
                    for m in layout["mips"]
                )
                self.assertEqual(dds[148:], expected_payload)

                scan_out = os.path.join(self.tmp.name, f"scan_cube{mode}.json")
                with redirect_stdout(io.StringIO()):
                    ttpf.scan_pools([path], scan_out)
                with open(scan_out, encoding="utf-8") as f:
                    total = json.load(f)["total"]
                self.assertEqual((total["cubemaps"], total["cubemaps_full"]), (1, 1))
                self.assertEqual((total["chunk_metadata_ok"], total["chunk_metadata_fail"]), (1, 0))
                self.assertEqual((total["after_full"], total["after_skip"]), (1, 0))

    def test_cubemap_negative_controls(self):
        import io
        from contextlib import redirect_stdout

        # Wrong chunk metadata (code 4 = 4 pages instead of 6 for chunk 0).
        bad_meta = os.path.join(self.tmp.name, "cube_bad_meta.ttpf")
        self._build_cubemap_pool(bad_meta, non_tail=1, meta=(4 | (21 << 5)))
        pool_bm = ttpf.Pool(bad_meta)
        self.addCleanup(pool_bm.close)
        abm = ttpf.analyze(pool_bm, 0)
        self.assertIn("chunk metadata mismatch", abm["blocked"])
        ok_meta, _ = ttpf.validate_chunk_metadata(pool_bm, abm["descriptor"], abm["allocation_span"])
        self.assertFalse(ok_meta)

        # depth != 6 rejected.
        bad_depth = os.path.join(self.tmp.name, "cube_bad_depth.ttpf")
        self._build_cubemap_pool(bad_depth, non_tail=0, depth=4)
        pool_bd = ttpf.Pool(bad_depth)
        self.addCleanup(pool_bd.close)
        abd = ttpf.analyze(pool_bd, 0)
        self.assertIn("unsupported cubemap depth", abd["blocked"])

        # Invalid mode (mode=22 with non_tail=0) rejected.
        bad_mode = os.path.join(self.tmp.name, "cube_bad_mode.ttpf")
        self._build_cubemap_pool(bad_mode, non_tail=0, mode=22)
        pool_bmod = ttpf.Pool(bad_mode)
        self.addCleanup(pool_bmod.close)
        abmod = ttpf.analyze(pool_bmod, 0)
        self.assertIn("unsupported cubemap mode", abmod["blocked"])
        with redirect_stdout(io.StringIO()):
            self.assertEqual(ttpf.check(pool_bmod, 0), 2)

    def test_cubemap_first_tail_zero_and_single_mip_check(self):
        import io
        from contextlib import redirect_stdout

        base = ttpf.align(16 + 24 + 32, 4096)
        # 32x32 BC1 4-mip and 1-mip cubemaps: every mip fits in one 4 KiB tail tile (first_tail == 0).
        for mips, name in ((4, "cube_tail0.ttpf"), (1, "cube_1mip.ttpf")):
            w = h = 32
            layout = ttpf.cubemap_surface_layout(w, h, mips, 8, 4, 0)
            self.assertEqual(layout["first_tail"], 0 if mips > 1 else 1)
            buf = bytearray(layout["full_bytes"])
            for face in range(6):
                color = (face * 35, 60 + face * 25, 20 + face * 30)
                for m in layout["mips"]:
                    lin = solid_bc1(color) * (m["blocks_w"] * m["blocks_h"])
                    retile_to(layout, m, lin, buf, base_offset=face * layout["face_size"])
            path = os.path.join(self.tmp.name, name)
            rec = pack_etpf_record(w, h, mips, 0, 71, 6, 2, 18, base, meta=0, extra=0)
            write_rds5_pool(path, [rec], [bytes(buf)])
            pool = ttpf.Pool(path)
            self.addCleanup(pool.close)
            out = io.StringIO()
            with redirect_stdout(out):
                rc = ttpf.check(pool, 0)
            self.assertEqual(rc, 0)
            res = json.loads(out.getvalue())
            self.assertEqual(res["first_tail"], 0 if mips > 1 else 1)
            self.assertIsNone(res["tail_origin_control"])
            if mips == 1:
                self.assertIsNone(res["max_error"])
            else:
                self.assertLessEqual(res["max_error"], 1.0)

        # Mid-chunk base mismatch rejected by validate_chunk_metadata.
        misaligned = os.path.join(self.tmp.name, "cube_mid_chunk.ttpf")
        rec = pack_etpf_record(32, 32, 1, 0, 71, 6, 2, 18, base + 4096, meta=6, extra=0)
        write_rds5_pool(misaligned, [rec], [bytes(6 * 4096)])
        pool_m = ttpf.Pool(misaligned)
        self.addCleanup(pool_m.close)
        ok_meta, _ = ttpf.validate_chunk_metadata(pool_m, pool_m.descriptor(0), 6 * 4096)
        self.assertFalse(ok_meta)

        # non_tail == 3 alignment-padding validation (align_group 1/2/3 positive + negative).
        # Group 1: chunk0 (4 pages) + pad (12) == 16; chunks = [4, 16, 64].
        # Group 2: chunk0 (1) + chunk1 (3) + pad (12) == 16.
        # Group 3: chunk0 (1) + chunk1 (3) + pad (4) == 8.
        cases = [
            ("g1_ok", (4 | (11 << 5) | (15 << 10)), (1 << 19) | (12 << 21), [4, 16, 64], True),
            ("g1_bad", (4 | (11 << 5) | (15 << 10)), (1 << 19) | (11 << 21), [4, 16, 64], False),
            ("g2_ok", (1 | (3 << 5) | (11 << 10)), (2 << 19) | (12 << 21), [1, 3, 16], True),
            ("g3_ok", (1 | (3 << 5) | (8 << 10)), (3 << 19) | (4 << 21), [1, 3, 8], True),
            ("g0_bad", (1 | (3 << 5) | (8 << 10)), (0 << 19) | (4 << 21), [1, 3, 8], False),
        ]
        for tag, val20, hi_extra, page_counts, expected in cases:
            meta = val20 & 0x7FF
            extra = ((val20 >> 11) & 0x1FF) | hi_extra
            p_path = os.path.join(self.tmp.name, f"align_{tag}.ttpf")
            chunks = [bytes(pg * 4096) for pg in page_counts]
            span = sum(len(c) for c in chunks)
            r = pack_etpf_record(256, 256, 6, 3, 71, 1, 1, 4, base, meta=meta, extra=extra)
            write_rds5_pool(p_path, [r], chunks)
            pl = ttpf.Pool(p_path)
            self.addCleanup(pl.close)
            ok_al, _ = ttpf.validate_chunk_metadata(pl, pl.descriptor(0), span)
            self.assertEqual(ok_al, expected, tag)


class SyntheticVolumePoolTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def _build_volume_pool(self, path, width, height, depth, fmt, mips=1, mode=2):
        eb = ttpf.element_bytes(fmt)
        if fmt in ttpf.VOLUME_FLOAT_FORMATS and mips == 1:
            layout = ttpf.volume_surface_layout(width, height, depth, mips, eb)
            channels = ttpf.VOLUME_FLOAT_FORMATS[fmt]
            vals = []
            for z in range(depth):
                for y in range(height):
                    for x in range(width):
                        if channels == 1:
                            vals.append(10.0 + 0.05 * z + 0.1 * x + 0.1 * y)
                        else:
                            vals.extend((
                                10.0 + 0.02 * z + 0.05 * x,
                                5.0 + 0.02 * z + 0.05 * y,
                                8.0 + 0.01 * z,
                                1.0,
                            ))
            linear = struct.pack(f"<{len(vals)}e", *vals)
            tiled = retile_volume(layout, linear)
        else:
            layout = None
            linear = b""
            tiled = b"\x00" * 4096
        base = ttpf.align(16 + 24 + 32, 4096)
        rec = pack_etpf_record(width, height, mips, 0, fmt, depth, 3, mode, base)
        write_rds5_pool(path, [rec], [tiled])
        return layout, linear, tiled

    def test_volume_fmt54_and_fmt10_round_trip_check_export_and_scan(self):
        import io
        from contextlib import redirect_stdout

        cases = [
            # fmt=54 (R16_FLOAT): depth=8 pads to block_d=16 -> padded_d=16
            (16, 8, 8, 54, 16, 16),
            # fmt=10 (R16G16B16A16_FLOAT): block_d=8 -> padded_d=8
            (8, 8, 8, 10, 8, 8),
        ]
        for w, h, d, fmt, exp_bd, exp_pd in cases:
            with self.subTest(dims=(w, h, d), fmt=fmt):
                path = os.path.join(self.tmp.name, f"vol_fmt{fmt}.ttpf")
                layout, linear, tiled = self._build_volume_pool(path, w, h, d, fmt)
                pool = ttpf.Pool(path)
                self.addCleanup(pool.close)

                a = ttpf.analyze(pool, 0)
                self.assertEqual(a["shape"], "volume")
                self.assertTrue(a["span_matches"])
                self.assertTrue(a["full_chain"])
                self.assertEqual((a["layout"]["block_d"], a["layout"]["padded_d"]), (exp_bd, exp_pd))

                desc = ttpf.describe(pool, 0)
                self.assertEqual(desc["shape"], "volume")
                self.assertEqual((desc["block_d"], desc["padded_d"]), (exp_bd, exp_pd))

                # Byte-exact 3D detile round-trip.
                self.assertEqual(ttpf.detile_volume(layout, tiled), linear)

                buf = io.StringIO()
                with redirect_stdout(buf):
                    rc = ttpf.check(pool, 0)
                res = json.loads(buf.getvalue())
                self.assertEqual(rc, 0, res)
                self.assertLess(res["volume_3d_z_diff"], 0.5 * res["volume_2d_control_z_diff"])

                out_dds = os.path.join(self.tmp.name, f"vol_fmt{fmt}.dds")
                with redirect_stdout(io.StringIO()):
                    self.assertEqual(ttpf.export(pool, 0, out_dds), 0)
                with open(out_dds, "rb") as f:
                    dds = f.read()
                self.assertEqual(dds[:4], b"DDS ")
                dds_depth = struct.unpack_from("<I", dds, 24)[0]
                caps2 = struct.unpack_from("<I", dds, 112)[0]
                self.assertEqual(dds_depth, d)
                self.assertEqual(caps2 & 0x200000, 0x200000)
                dxgi_fmt, dim, misc, array_size, _ = struct.unpack_from("<IIIII", dds, 128)
                self.assertEqual((dxgi_fmt, dim, misc, array_size), (fmt, 4, 0, 1))
                self.assertEqual(dds[148:], linear)

                scan_out = os.path.join(self.tmp.name, f"scan_vol{fmt}.json")
                with redirect_stdout(io.StringIO()):
                    ttpf.scan_pools([path], scan_out)
                with open(scan_out, encoding="utf-8") as f:
                    total = json.load(f)["total"]
                self.assertEqual((total["volumes"], total["volumes_full"]), (1, 1))
                self.assertEqual((total["after_full"], total["after_skip"]), (1, 0))

    def test_volume_negative_controls(self):
        import io
        from contextlib import redirect_stdout, redirect_stderr

        # mips=2 volume rejected.
        bad_mips = os.path.join(self.tmp.name, "vol_mips2.ttpf")
        self._build_volume_pool(bad_mips, 16, 8, 8, 54, mips=2)
        pool_m = ttpf.Pool(bad_mips)
        self.addCleanup(pool_m.close)
        am = ttpf.analyze(pool_m, 0)
        self.assertIn("unsupported 3D volume", am["blocked"])
        with redirect_stdout(io.StringIO()):
            self.assertEqual(ttpf.check(pool_m, 0), 2)

        # BC volume (fmt=71) rejected.
        bad_bc = os.path.join(self.tmp.name, "vol_bc1.ttpf")
        self._build_volume_pool(bad_bc, 16, 16, 8, 71, mips=1)
        pool_bc = ttpf.Pool(bad_bc)
        self.addCleanup(pool_bc.close)
        abc = ttpf.analyze(pool_bc, 0)
        self.assertIn("unsupported 3D volume", abc["blocked"])
        with redirect_stderr(io.StringIO()):
            self.assertEqual(ttpf.export(pool_bc, 0, os.path.join(self.tmp.name, "bad_vol.dds")), 2)


if __name__ == "__main__":
    unittest.main()
