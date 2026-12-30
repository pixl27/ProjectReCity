"""TG_SIZE_EN: the compute thread-group SGPR (COMPUTE_PGM_RSRC2 bit 10).

Standard library only; no GPU, no LLVM, no game files.

With TG_SIZE_EN set, the SGPR after the user data and the enabled workgroup ids holds the number of waves in the
workgroup in bits [5:0] and the wave's index in it in bits [11:6] (Mesa, src/amd/common/nir/
ac_nir_lower_intrinsics_to_args.c, GFX6-10: load_num_subgroups = tg_size[5:0], load_subgroup_id = tg_size[11:6];
a wave64 compute shader's local invocation index is mbcnt(~0, tg_size & 0xfc0)). The translator writes that value
in the prologue: thread i is in wave i / W (W = 32 or 64), the rule s_get_waveid_in_workgroup uses. Bits above 11
are 0. Not measured on hardware; the wave32/wave64 cases here compute the expected word from the group size and
the invocation's place in it.
"""
import os
import struct
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lds_run as L  # noqa: E402
import spirv_mini_interp as si  # noqa: E402
import support  # noqa: E402

# RSRC2 fields: USER_SGPR = 4 (bits 5:1), TGID_X/Y/Z_EN (bits 7..9), TG_SIZE_EN (bit 10), TIDIG_COMP_CNT (12:11).
USER4 = 4 << 1
TGID_X = 1 << 7
TGID_XYZ = 7 << 7
TG_SIZE = 1 << 10


def fssm(rsrc2, size, wave32):
    """An FSSM header carrying RSRC2, the group size and the wave size flag (0x20 at 0xD4 = wave32)."""
    blob = bytearray(0x148)
    blob[0:4] = b"FSSM"
    struct.pack_into("<4I", blob, 0x138, rsrc2, *size)
    struct.pack_into("<I", blob, 0xD4, 0x20 if wave32 else 0)
    return bytes(blob)


def translate(body, rsrc2, size, wave32, tid):
    """Translate a body that stores the TG_SIZE SGPR to this invocation's 32-byte output slot."""
    # TIDIG_COMP_CNT (bits 12:11) sets how many of v0..v2 the thread id occupies.
    rsrc2 = (rsrc2 & ~(3 << 11)) | (tid << 11)
    return support.translate_lines("cs_tg_size", list(body) + ["s_endpgm"],
                                   fssm=fssm(rsrc2, size, wave32))


def run(size, wave32, tgid_mask, tid, tg_reg, linear_body, lanes, wg=(0, 0, 0)):
    rsrc2 = USER4 | tgid_mask | TG_SIZE
    size_body = [f"v_mov_b32_e32 v20, s{tg_reg}", "v_mov_b32_e32 v31, v30",
                 "buffer_store_dword v20, v31, s[0:3], 0 offen"]
    body = list(linear_body) + size_body
    spv = translate(body, rsrc2, size, wave32, tid)
    sx, sy, sz = size

    def inputs_for(i):
        x = i % sx
        y = (i // sx) % sy
        z = i // (sx * sy)
        return {"%wg_id": wg, "%local_id": (x, y, z), "%sg_lane": i}

    mem = si.run_workgroup(spv, lanes, 32 if wave32 else 64, inputs_for=inputs_for,
                           push_constants=L.VSHARP + [0] * 28, memory={})
    return [L.out(mem, i, 0) for i in range(lanes)]


class TestComputeThreadGroupSize(unittest.TestCase):
    def test_one_dimensional_wave32(self):
        # 64 threads, 2 waves of 32; workgroup id x in s4, the group word in s5.
        size = (64, 1, 1)
        body = ["v_lshlrev_b32_e32 v30, 5, v0"]        # slot = x * 32
        got = run(size, True, TGID_X, 0, 5, body, 64)
        waves = 2
        for i in range(64):
            with self.subTest(i=i):
                self.assertEqual(got[i], (waves & 0x3F) | ((i // 32) << 6))

    def test_three_dimensional_wave32(self):
        # 8 x 4 x 3 = 96 threads, 3 waves; workgroup ids in s4..s6, the group word in s7.
        size = (8, 4, 3)
        body = ["v_lshl_add_u32 v29, v1, 3, v0",       # x + y * 8
                "v_lshl_add_u32 v29, v2, 5, v29",      # + z * 32
                "v_lshlrev_b32_e32 v30, 5, v29"]       # slot = index * 32
        got = run(size, True, TGID_XYZ, 2, 7, body, 96)
        waves = 3
        for i in range(96):
            with self.subTest(i=i):
                self.assertEqual(got[i], (waves & 0x3F) | ((i // 32) << 6))

    def test_three_dimensional_wave64_partial_last_wave(self):
        # 96 threads in wave64: two waves, the second with 32 lanes. Bits above 11 stay 0.
        size = (8, 4, 3)
        body = ["v_lshl_add_u32 v29, v1, 3, v0",
                "v_lshl_add_u32 v29, v2, 5, v29",
                "v_lshlrev_b32_e32 v30, 5, v29"]
        got = run(size, False, TGID_XYZ, 2, 7, body, 96)
        waves = 2
        for i in range(96):
            with self.subTest(i=i):
                self.assertEqual(got[i], (waves & 0x3F) | ((i // 64) << 6))
                self.assertEqual(got[i] >> 12, 0)

    def test_whole_value_after_three_workgroup_ids(self):
        # The group word is the SGPR right after s4/s5/s6 = workgroup id x/y/z, whatever the ids are.
        size = (32, 1, 1)
        body = ["v_lshlrev_b32_e32 v30, 5, v0"]
        got = run(size, True, TGID_XYZ, 0, 7, body, 32, wg=(5, 6, 7))
        self.assertEqual(got[0], 1)                     # one wave of 32
        self.assertEqual(got[31], 1)
        self.assertTrue(all(v == 1 for v in got))


if __name__ == "__main__":
    unittest.main()
