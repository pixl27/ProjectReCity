"""Wave32 s_or_saveexec_b32 to vcc_hi: VCC_HI is an ordinary 32-bit scalar register there.

RDNA2 ISA (SOP1): D = EXEC; EXEC = EXEC | S0; SCC = (EXEC != 0). In wave32 the saved mask may be written to
VCC_HI (SGPR 107); a later v_cndmask_b32_e64 reads it as its mask operand and s_mov_b32 exec_lo restores EXEC
from it. The translator stores the per-lane mask in %vcc_hi and reads mask operands of vcc_hi from %vcc_hi (in
wave64 it remains the upper half of %vcc).

Each lane stores whether the mask selected it (v_cndmask) and whether its restored EXEC bit is set afterwards.
Standard library only; no LLVM, GPU or game files.
"""
import os
import struct
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import support  # noqa: E402
from lds_run import VSHARP, fssm, out, prologue, store  # noqa: E402
from test_loop_ballot_barrier import run_compute_workgroup  # noqa: E402


def translate(mask):
    lines = prologue() + [
        "v_mov_b32_e32 v5, 0",
        f"s_mov_b32 exec_lo, {mask:#x}",
        "s_or_saveexec_b32 vcc_hi, -1",          # vcc_hi = old EXEC; EXEC = all lanes
        "v_cndmask_b32_e64 v5, 0, 1, vcc_hi",    # selected iff the old EXEC bit is set
        "s_mov_b32 exec_lo, vcc_hi",             # restore old EXEC
        "v_mov_b32_e32 v6, 0",
        "v_mov_b32_e32 v6, 1",                   # active lanes write 1, inactive keep 0
        "s_mov_b32 exec_lo, -1",
    ] + store("v5", 0) + store("v6", 1) + ["s_endpgm"]
    ff = bytearray(fssm())
    struct.pack_into("<I", ff, 0xD4, 0x20)       # FSSM header: wave32
    return support.translate_lines("cs_saveexec_vcc_hi", lines, fssm=bytes(ff))


class SaveExecVccHiTests(unittest.TestCase):
    def test_saved_exec_mask_round_trip(self):
        for mask in (0x0000000F, 0x00000001, 0x80000001, 0xAAAAAAAA, 0xFFFFFFFF, 0x00000000):
            with self.subTest(mask=hex(mask)):
                memory = run_compute_workgroup(translate(mask), 32, 32, push_constants=VSHARP + [0] * 28,
                                               memory={})
                for lane in range(32):
                    bit = (mask >> lane) & 1
                    self.assertEqual((out(memory, lane, 0), out(memory, lane, 1)), (bit, bit), f"lane {lane}")


if __name__ == "__main__":
    unittest.main()
