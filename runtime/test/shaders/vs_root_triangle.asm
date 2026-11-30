; d3d12_triangle_test: vertex ID in v0. Clip-space XY is
; (-0.5,+0.5), (+0.5,+0.5), (-0.5,-0.5), with Z=0 and W=1.
	v_and_b32_e32 v1, 1, v0
	v_lshrrev_b32_e32 v2, 1, v0
	v_cvt_f32_u32_e32 v1, v1
	v_cvt_f32_u32_e32 v2, v2
	v_add_f32_e32 v1, -0.5, v1
	v_sub_f32_e32 v2, 0.5, v2
	v_mov_b32_e32 v3, 0
	v_mov_b32_e32 v4, 1.0
	exp pos0 v1, v2, v3, v4 done
	s_endpgm
