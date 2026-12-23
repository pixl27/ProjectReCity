"""Mesh shader primitive index clamping: an index field past the vertex count becomes vertex_count - 1.

The program is fixtures/ms_prim_clamp.asm (hand-written, no game data): 72 threads in two wave64 waves, m0 =
6 primitives << 12 | 5 vertices. Thread t exports vertex t and primitive t with indices (t, 300 + t, 511) in the
three 9-bit fields and the null-primitive bit on odd threads. The second and third fields are past the 5 vertices,
and so is the first one for t = 5. Translated as MeshEXT and with --mesh-compute, both modules run through
spirv_mini_interp.run_workgroup as one 72-invocation workgroup on a 64-wide subgroup.

The rules, from Mesa's NGG mesh lowering:
  * ms_prim_exp_arg_ch1 (src/amd/common/nir/ac_nir_lower_ngg_mesh.c): each primitive index is
    `nir_umin(index, num_vtx - 1)` (an unsigned subtraction, so 0 vertices wraps the bound to 0xFFFFFFFF).
  * lower_ms_set_vertex_and_primitive_count: if either the vertex or the primitive count is zero, both are zero.
    So a mesh with no vertices never writes a primitive whose indices would name a vertex that does not exist
    (the shader may still have issued a null primitive with garbage fields).
Expected on m0 = 6 prims << 12 | 5 verts: counts (5, 6); vertices 0..4; primitives 0..5 with indices
(min(t, 4), 4, 4), culled exactly when t is odd. With 0 vertices and 3 primitives (m0 = 0x3000), or 5 vertices and
0 primitives (m0 = 0x0005), both counts are (0, 0) and nothing is written.
"""
import os
import struct
import unittest

import support
import rdna2spirv
import spirv_mini_interp as si

FIXTURE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "fixtures", "ms_prim_clamp.asm")
THREADS = MAX_OUT = 72
VERTS, PRIMS = 5, 6
OUT = 0x10000                   # --mesh-compute: the workgroup's slot, at the output address
ONE = 0x3F800000


def _dxbc_psv0(threads, max_vertices, max_primitives):
    """A DXBC container with one PSV0 part: a triangle mesh shader (stage 13) and its limits."""
    r = bytearray(48)
    struct.pack_into("<HH", r, 12, max_vertices, max_primitives)
    r[24] = 13
    r[27] = 2
    struct.pack_into("<III", r, 36, threads, 1, 1)
    part = struct.pack("<I", len(r)) + bytes(r)
    hdr = 32 + 4
    return (b"DXBC" + bytes(16) + struct.pack("<III", 1, hdr + 8 + len(part), 1) + struct.pack("<I", hdr) +
            b"PSV0" + struct.pack("<I", len(part)) + part)


def _translate(mesh_compute, m0="0x6005"):
    with open(FIXTURE, encoding="utf-8") as f:
        lines = [ln.split(";")[0].strip() for ln in f]
    lines = [ln for ln in lines if ln]
    lines = [f"s_mov_b32 m0, {m0}" if ln.startswith("s_mov_b32 m0,") else ln for ln in lines]
    old = rdna2spirv.MESH_COMPUTE
    rdna2spirv.MESH_COMPUTE = mesh_compute
    try:
        spv = support.translate_lines("ms_prim_clamp", lines, dxbc=_dxbc_psv0(THREADS, MAX_OUT, MAX_OUT))
        layout = rdna2spirv.translate.last_gen.msc_layout if mesh_compute else None
    finally:
        rdna2spirv.MESH_COMPUTE = old
    return spv, layout


def _run(spv, push_constants):
    return si.run_workgroup(
        spv, THREADS, 64, push_constants=push_constants, memory={}, return_outputs=True,
        inputs_for=lambda i: {"%wg_id": (0, 0, 0), "%num_wg": (1, 1, 1), "%local_index": i, "%sg_lane": i % 64})


def _f32(x):
    return struct.unpack("<I", struct.pack("<f", x))[0]


def _vertex(t):
    return (_f32(t), 0, 0, ONE) if t < VERTS else None


def _primitive(t):
    """Primitive t's three indices (clamped to VERTS - 1) and whether it is culled, or None past the count."""
    return ((min(t, VERTS - 1), VERTS - 1, VERTS - 1), bool(t & 1)) if t < PRIMS else None


class MeshPrimitiveClamp(unittest.TestCase):
    def test_mesh_shader_clamps_indices(self):
        spv, _ = _translate(False)
        self.assertIn("OpEntryPoint MeshEXT", spv)
        _, outs = _run(spv, [0] * 36)
        for t, out in enumerate(outs):
            with self.subTest(invocation=t):
                self.assertEqual(out["OpSetMeshOutputsEXT"], (VERTS, PRIMS))
                pos, idx, cull = out["%ms_out_pos"], out["%ms_prim_idx"], out["%ms_cull"]
                self.assertEqual(pos[4 * t:4 * t + 4], _vertex(t) or (0, 0, 0, 0))
                prim = _primitive(t)
                self.assertEqual(idx[3 * t:3 * t + 3], prim[0] if prim else (0, 0, 0))
                self.assertEqual(cull[t], int(prim[1]) if prim else 0)
                others = [w for k, w in enumerate(pos) if k // 4 != t] + \
                         [w for k, w in enumerate(idx) if k // 3 != t] + [w for k, w in enumerate(cull) if k != t]
                self.assertFalse(any(others), "a write into another invocation's vertex or primitive")

    def test_mesh_compute_slot_clamps_indices(self):
        spv, lay = _translate(True)
        self.assertIn("OpEntryPoint GLCompute", spv)
        memory, _ = _run(spv, [0] * 36 + [OUT, 0])
        self.assertEqual((memory.get(OUT), memory.get(OUT + 4)), (VERTS, PRIMS))
        written = {OUT, OUT + 4}
        for t in range(MAX_OUT):
            with self.subTest(thread=t):
                v = OUT + lay["vertices"] + t * lay["vertex_stride"]
                words = tuple(memory.get(v + 4 * k) for k in range(4))
                self.assertEqual(words, _vertex(t) or (None,) * 4)
                p = OUT + lay["primitives"] + t * lay["primitive_stride"]
                words = tuple(memory.get(p + 4 * k) for k in range(4))
                prim = _primitive(t)
                self.assertEqual(words, prim[0] + (int(prim[1]),) if prim else (None,) * 4)
                written |= {v + 4 * k for k in range(4) if _vertex(t)} | {p + 4 * k for k in range(4) if prim}
        self.assertEqual(sorted(set(memory) - written), [], "stores outside the header, vertices and primitives")

    def test_either_count_zero_draws_nothing(self):
        for m0 in ("0x3000", "0x0005"):     # 3 primitives and 0 vertices, or 5 vertices and 0 primitives
            with self.subTest(m0=m0):
                spv, _ = _translate(False, m0)
                _, outs = _run(spv, [0] * 36)
                for t, out in enumerate(outs):
                    self.assertEqual(out["OpSetMeshOutputsEXT"], (0, 0))
                    self.assertFalse(any(out["%ms_out_pos"]) or any(out["%ms_prim_idx"]) or any(out["%ms_cull"]),
                                     f"invocation {t} wrote an output with a zero count")
                spv, lay = _translate(True, m0)
                memory, _ = _run(spv, [0] * 36 + [OUT, 0])
                self.assertEqual((memory.get(OUT), memory.get(OUT + 4)), (0, 0))
                self.assertEqual(sorted(memory), [OUT, OUT + 4], "mesh-compute wrote a vertex or primitive")


if __name__ == "__main__":
    unittest.main()
