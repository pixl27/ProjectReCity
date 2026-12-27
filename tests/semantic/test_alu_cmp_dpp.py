"""VOPC with DPP (`v_cmp_*_dpp`): the 8-byte VOPC form gfx11 decodes and the game's gfx1013 pipeline-library shaders
use (tools/rdna2_decode.py decodes it from its words; llvm-mc's gfx1013 table rejects it).

The words measured in the library (lib_cs_01473 family): word 0 is the VOPC e32 word with the src0 field 250
(DPP16) or 233/234 (DPP8); word 1 carries the DPP controls in the VOP2 DPP16 layout; the destination is VCC.
The DPP rules are those of the VOP1/VOP2 DPP forms: row_mask/bank_mask choose which lanes update, an enabled lane
writes the comparison of the shuffled src0 against src1, a disabled lane keeps its old VCC bit.

Hand-written programs only; run across every lane of the wave with spirv_mini_interp.run_workgroup.
"""
import struct
import unittest

import support
import spirv_mini_interp as si

import rdna2spirv  # noqa: E402 (imported by support too; the WAVE64_EMULATE switch is read at translate time)

VSHARP = [0, 0, 0x1000, 0x31016FAC]


def fssm(lanes):
    h = bytearray(0x148)
    struct.pack_into("<4I", h, 0x138, 0x8088, lanes, 1, 1)
    return bytes(h)


def program(lanes, mods, init_vcc=False):
    def store(d, at):
        return [f"v_mov_b32_e32 v20, {d}", f"v_add_nc_u32_e32 v21, {at}, v22",
                "buffer_store_dword v20, v21, s[0:3], 0 offen"]

    lines = ["v_mbcnt_lo_u32_b32 v1, -1, 0"]
    if lanes == 64:
        lines.append("v_mbcnt_hi_u32_b32 v1, -1, v1")
    lines += ["v_cvt_f32_u32_e32 v5, v1", "v_mov_b32_e32 v6, v1"]
    if init_vcc:
        lines.append("v_cmp_eq_u32_e32 vcc, 0, 0")   # every lane's VCC bit set before the compare
    lines += [f"v_cmp_gt_f32_dpp vcc, v5, v5 {mods}",
              "v_cndmask_b32_e32 v7, 0, 1, vcc",
              "v_lshlrev_b32_e32 v22, 2, v1"]
    return lines + store("v7", 0) + ["s_endpgm"]


def translate(lines, lanes, emulate=False):
    old = rdna2spirv.WAVE64_EMULATE
    rdna2spirv.WAVE64_EMULATE = emulate
    try:
        return support.translate_lines("cs_cmp_dpp", lines, fssm=fssm(lanes))
    finally:
        rdna2spirv.WAVE64_EMULATE = old


def run(spv, lanes):
    return si.run_workgroup(
        spv, lanes, lanes,
        inputs_for=lambda i: {"%wg_id": (0, 0, 0), "%local_id": (i, 0, 0), "%sg_lane": i},
        push_constants=VSHARP + [0] * 28, memory={})


class CmpDpp(unittest.TestCase):
    def check(self, lanes, mods, shuffled, enabled=None, init_vcc=False):
        """Compare v5 (float of the lane id) against the shuffled lane; expected 1 where it is greater."""
        spv = translate(program(lanes, mods, init_vcc), lanes)
        memory = run(spv, lanes)
        for lane in range(lanes):
            want = (shuffled(lane) > lane)
            if enabled is not None and not enabled(lane):
                want = True if init_vcc else False    # the old VCC bit survives a disabled lane
            self.assertEqual(bool(memory[4 * lane]), want, f"lane {lane}")

    def test_wave32_quad_perm_swap(self):
        self.check(32, "quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf bound_ctrl:1", lambda l: l ^ 1)

    def test_wave64_quad_perm_swap(self):
        self.check(64, "quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf bound_ctrl:1", lambda l: l ^ 1)

    def test_wave32_dpp8_swap_halves(self):
        self.check(32, "dpp8:[4,5,6,7,0,1,2,3]", lambda l: l ^ 4)

    def test_wave32_row_and_bank_masks_keep_the_old_bit(self):
        # Only lanes 0..3 have row bit 0 and bank bit 0: they compare; the others keep the old VCC bit (set).
        self.check(32, "quad_perm:[1,0,3,2] row_mask:0x1 bank_mask:0x1 bound_ctrl:1",
                   lambda l: l ^ 1, enabled=lambda l: l < 4, init_vcc=True)

    def test_wave64_emulated_translates(self):
        # The library's wave64 programs are translated with --wave64-emulate, which lowers DPP to workgroup memory
        # rounds and subgroup operations are not used. (spirv_mini_interp rejects the barrier loop; the value
        # checks above cover the comparison and the DPP write mask on the native path.)
        lines = program(64, "quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf bound_ctrl:1")
        spv = translate(lines, 64, emulate=True)
        gen = rdna2spirv.translate.last_gen
        self.assertTrue(gen.wave64 and gen.emulate)
        self.assertNotIn("OpGroupNonUniform", spv)


if __name__ == "__main__":
    unittest.main()
