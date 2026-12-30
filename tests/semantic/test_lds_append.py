"""ds_append: the scalar append to the dword at M0 + offset.

RDNA2 ISA (DS_APPEND): the base address comes from M0 and the 16-bit offset; the wave adds BITCOUNT(EXEC), the
number of active lanes, to that dword once and returns the old value to VDST. Every active lane receives the same
old value; inactive lanes keep VDST. The translator runs the atomic in lane 0 and broadcasts its result over the
wave (OpGroupNonUniformShuffle in wave32/wave64, the %x_buf exchange under --wave64-emulate).

Standard library only; no LLVM, GPU or game files.
"""
import os
import struct
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
TOOLS_DIR = os.environ.get("RECITY_TOOLS_DIR") or os.path.join(ROOT, "tools")
sys.dont_write_bytecode = True
for _path in (HERE, TOOLS_DIR):
    if _path not in sys.path:
        sys.path.insert(0, _path)
import rdna2spirv  # noqa: E402
import support  # noqa: E402
from lds_run import VSHARP, fssm, out, prologue, store  # noqa: E402
from test_loop_ballot_barrier import run_compute_workgroup  # noqa: E402

SENTINEL = 0xDEAD


def translate(wave, mask, init=5, addr=8, m0=0, off=None):
    if off is None:
        off = addr  # M0 is 0 unless the case sets it; the offset holds the byte address
    lines = prologue() + [
        f"v_mov_b32_e32 v1, {addr:#x}",
        f"v_mov_b32_e32 v2, {init:#x}",
        "ds_write_b32 v1, v2",
        "s_barrier",
    ]
    if m0:
        lines.append(f"s_mov_b32 m0, {m0:#x}")
    lines += [
        f"v_mov_b32_e32 v5, {SENTINEL:#x}",
        f"s_mov_b32 exec_lo, {mask & 0xFFFFFFFF:#x}" if wave == 32
        else f"s_mov_b64 exec, {mask & ((1 << 64) - 1):#x}",
        f"ds_append v5 offset:{off}",
        "s_mov_b32 exec_lo, -1" if wave == 32 else "s_mov_b64 exec, -1",
        "s_waitcnt lgkmcnt(0)",
        "s_barrier",
        f"v_mov_b32_e32 v1, {addr:#x}",
        "ds_read_b32 v6, v1",
        "s_waitcnt lgkmcnt(0)",
    ] + store("v5", 0) + store("v6", 1) + ["s_endpgm"]
    ff = bytearray(fssm())
    struct.pack_into("<I", ff, 0xD4, 0x20 if wave == 32 else 0)
    emulate = wave == 64
    old = rdna2spirv.WAVE64_EMULATE
    rdna2spirv.WAVE64_EMULATE = emulate
    try:
        return support.translate_lines("cs_ds_append", lines, fssm=bytes(ff))
    finally:
        rdna2spirv.WAVE64_EMULATE = old


class DsAppendTests(unittest.TestCase):
    def check(self, wave, emulate, mask, init=5, addr=8, m0=0, off=None):
        spv = translate(wave, mask, init, addr, m0, off)
        threads = wave
        subgroup = 32 if emulate or wave == 32 else 64
        memory = run_compute_workgroup(spv, threads, subgroup, push_constants=VSHARP + [0] * 28, memory={},
                                       size_xyz=(threads, 1, 1))
        count = bin(mask).count("1")
        for lane in range(threads):
            active = (mask >> lane) & 1
            self.assertEqual(out(memory, lane, 0), init if active else SENTINEL, f"lane {lane} old")
            self.assertEqual(out(memory, lane, 1), (init + count) & 0xFFFFFFFF, f"lane {lane} new")

    def test_wave32_masks_and_m0(self):
        self.check(32, False, 0xFFFFFFFF)
        self.check(32, False, 0x000000F0)
        self.check(32, False, 0x00000003, init=0xFFFFFFFE, addr=0x28, m0=0x20, off=8)

    def test_wave64_native_and_emulated(self):
        mask = 0x8000000100000003          # lanes 0, 1, 32 and 63
        self.check(64, False, mask)
        self.check(64, True, mask)
        both_halves = (1 << 64) - 1
        self.check(64, True, both_halves)


if __name__ == "__main__":
    unittest.main()
