"""s_sethalt in tools/rdna2spirv.py.

RDNA2 ISA (SOPP 0x0d): s_sethalt sets the wave's HALT bit to SIMM16[0] (1 = halt, 0 = clear); SIMM16[2] selects
FATAL_HALT instead. A halt right before s_endpgm ends the wave where the s_endpgm would, so the translation is the
same as without it; s_sethalt 0 changes nothing; a halt with more code after it is refused.

Hand-written listings only: no game files, no llvm-mc, no GPU.
"""
import struct
import unittest

import support

STORE = [
    "v_mov_b32 v0, s0",
    "v_mov_b32 v1, s1",
    "v_mov_b32 v2, 0x7fc00000",
    "global_store_dword v[0:1], v2, off",
]


def fssm(lanes):
    h = bytearray(0x148)
    struct.pack_into("<4I", h, 0x138, 0x8088, lanes, 1, 1)
    return bytes(h)


def translate(lines):
    return support.translate_lines("cs_sethalt", lines, fssm=fssm(64))


class Sethalt(unittest.TestCase):
    def test_halt_before_endpgm_keeps_the_store(self):
        plain = translate(STORE + ["s_endpgm"])
        halted = translate(STORE + ["s_sethalt 1", "s_endpgm"])
        self.assertEqual(halted, plain)

    def test_resume_is_a_no_op(self):
        plain = translate(STORE + ["s_endpgm"])
        resumed = translate(["s_sethalt 0"] + STORE + ["s_endpgm"])
        self.assertEqual(resumed, plain)

    def test_halt_before_more_code_is_refused(self):
        with self.assertRaises(support.rdna2spirv.Unsupported) as ctx:
            translate(STORE + ["s_sethalt 1", "v_add_nc_u32_e32 v0, v0, 1", "s_endpgm"])
        self.assertIn("s_sethalt", str(ctx.exception))


if __name__ == "__main__":
    unittest.main()
