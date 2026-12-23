; Mesh shader (NGG, wave64), PSV0: 72 threads, 72/72 outputs, triangles. Two waves: 64 lanes and 8.
; Thread t = s3[27:24] * 64 + mbcnt. Both waves send GS_ALLOC_REQ with m0 = 6 prims << 12 | 5 verts.
; Every thread exports vertex t, pos0 = (t, 0, 0, 1), and primitive t: index fields (t, 300 + t, 511) in bits
; [8:0], [18:10], [28:20]; null primitive (bit 31) when t is odd. The second and third fields point past the 5
; vertices, so they clamp to vertex_count - 1 = 4 (Mesa ms_prim_exp_arg_ch1: nir_umin(index, num_vtx - 1)); the
; first field is below the count for t < 5 and 5 for t = 5, which clamps to 4 too.
; Expected: counts (5, 6); vertices 0..4 at (t, 0, 0, 1); primitives 0..5 with indices (min(t, 4), 4, 4), culled
; exactly when t is odd; vertices 5..71 and primitives 6..71 are past the counts and write nothing.
v_mbcnt_lo_u32_b32 v0, -1, 0
v_mbcnt_hi_u32_b32 v0, -1, v0
s_bfe_u32 s4, s3, 0x40018
v_lshl_add_u32 v0, s4, 6, v0
s_mov_b32 m0, 0x6005
s_sendmsg sendmsg(MSG_GS_ALLOC_REQ)
v_cvt_f32_u32_e32 v1, v0
v_mov_b32_e32 v2, 0
v_mov_b32_e32 v3, 1.0
exp pos0 v1, v2, v2, v3 done
v_mov_b32_e32 v4, v0
v_add_nc_u32_e32 v5, 300, v0
v_lshlrev_b32_e32 v5, 10, v5
v_mov_b32_e32 v6, 511
v_lshlrev_b32_e32 v6, 20, v6
v_or3_b32 v4, v4, v5, v6
v_and_b32_e32 v7, 1, v0
v_cmp_ne_u32_e32 vcc, 0, v7
v_cndmask_b32_e64 v7, 0, 0x80000000, vcc
v_or_b32_e32 v4, v4, v7
exp prim v4, off, off, off done
s_endpgm
