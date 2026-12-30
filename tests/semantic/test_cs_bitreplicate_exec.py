"""Wave64 s_bitreplicate_b64_b32 to EXEC: the matching lane mask.

s_bitreplicate_b64_b32 D, S0 makes a 64-bit value y with y[2i] = y[2i+1] = S0[i], so y[j] = S0[j >> 1].
When D is EXEC, lane L is active iff bit (L >> 1) of S0 is set. The translator used to refuse a lane-mask
destination; it now sets each invocation's active bit from that bit. The listing writes v6 = 1 in active lanes and
0 elsewhere, then restores EXEC and stores v6, so the run observes all 64 active bits.

Standard library only; no LLVM, GPU or game data.
"""
import gc
import os
import struct
import sys
import tempfile
import unittest
import warnings

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TOOLS_DIR = os.environ.get("RECITY_TOOLS_DIR") or os.path.join(ROOT, "tools")
sys.dont_write_bytecode = True
for p in (HERE, TOOLS_DIR):
    if p not in sys.path:
        sys.path.insert(0, p)

import rdna2spirv  # noqa: E402
import spirv_mini_interp as si  # noqa: E402

STUB_DXBC = b"DXBC" + bytes(24) + struct.pack("<I", 0) + bytes(4)
VSHARP = [0, 0, 0xFFFFFFFF, 0x31016FAC]


def translate_cs(name, lines):
    with tempfile.TemporaryDirectory() as tmp:
        os.mkdir(os.path.join(tmp, "disasm"))
        os.mkdir(os.path.join(tmp, "fssm"))
        src = os.path.join(tmp, "disasm", name + ".s")
        with open(src, "w", encoding="utf-8", newline="\n") as f:
            f.write(f"; {name} synthetic\n")
            for text, size in lines:
                f.write(f"\t{text} ; encoding: [{','.join(['0x00'] * size)}]\n")
        with open(os.path.join(tmp, name + ".dxbc"), "wb") as f:
            f.write(STUB_DXBC)
        with open(os.path.join(tmp, "fssm", name + ".fssm"), "wb") as f:
            f.write(bytes(0x138) + struct.pack("<4I", 0x8020, 64, 1, 1))
        saved = dict(rdna2spirv.W64G_COUNTS)
        try:
            with warnings.catch_warnings():
                warnings.simplefilter("ignore", ResourceWarning)
                spv = rdna2spirv.translate(src)
                gc.collect()
        finally:
            rdna2spirv.W64G_COUNTS.clear()
            rdna2spirv.W64G_COUNTS.update(saved)
        return spv


def run_active_mask(lines):
    body = lines + [
        ("s_mov_b64 s[16:17], exec", 4),
        ("s_mov_b64 exec, -1", 4),
        ("v_mov_b32_e32 v6, 0", 4),
        ("s_mov_b64 exec, s[16:17]", 4),
        ("v_mov_b32_e32 v6, 1", 4),
        ("s_mov_b64 exec, -1", 4),
        ("v_lshlrev_b32_e32 v5, 2, v0", 4),
        ("buffer_store_dword v6, v5, s[0:3], 0 offen", 8),
        ("s_endpgm", 4),
    ]
    spv = translate_cs("cs_bitreplicate_exec", body)
    mem = si.run_workgroup(
        spv, 64, 64,
        inputs_for=lambda i: {"%wg_id": (0, 0, 0), "%local_id": (i, 0, 0), "%sg_lane": i},
        push_constants=VSHARP + [0] * 28, memory={})
    return [1 if mem[4 * lane] else 0 for lane in range(64)]


def bitreplicate(x):
    return sum(3 << (2 * i) for i in range(32) if (x >> i) & 1)


def mask_bits(mask64):
    return [1 if (mask64 >> lane) & 1 else 0 for lane in range(64)]


class BitreplicateExec(unittest.TestCase):
    def test_immediate_masks(self):
        for x in (0x000F000F, 0x00030003, 0x00010001, 0x0000000F, 0x80000001, 0xFFFFFFFF, 0):
            with self.subTest(x=hex(x)):
                got = run_active_mask([(f"s_bitreplicate_b64_b32 exec, {x:#x}", 8)])
                self.assertEqual(got, mask_bits(bitreplicate(x)))

    def test_register_source(self):
        x = 0x00FF00FF
        got = run_active_mask([(f"s_mov_b32 s2, {x:#x}", 4), ("s_bitreplicate_b64_b32 exec, s2", 8)])
        self.assertEqual(got, mask_bits(bitreplicate(x)))


if __name__ == "__main__":
    unittest.main()
