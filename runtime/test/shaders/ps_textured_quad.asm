; d3d12_textured_quad: root table 0 (s[0:1]) points to an eight-dword T#,
; root table 1 (s[2:3]) to a four-dword S#. Use the interpolated signed UVs
; with the bound sampler so wrap and clamp give distinct pixels.
	v_interp_p1_f32_e32 v2, v0, attr0.x
	v_interp_p2_f32_e32 v2, v1, attr0.x
	v_interp_p1_f32_e32 v3, v0, attr0.y
	v_interp_p2_f32_e32 v3, v1, attr0.y
	s_load_dwordx8 s[8:15], s[0:1], 0x0
	s_load_dwordx4 s[16:19], s[2:3], 0x0
	s_waitcnt lgkmcnt(0)
	image_sample v[4:7], v[2:3], s[8:15], s[16:19] dmask:0xf dim:SQ_RSRC_IMG_2D
	s_waitcnt vmcnt(0)
	exp mrt0 v4, v5, v6, v7 done vm
	s_endpgm
